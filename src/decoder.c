/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "decoder.h"
#include "bridge_types.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <drm_fourcc.h>
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/cpu.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
#include <va/va.h>

struct AppleHPDecoder {
	const AVCodec *av_codec;
	AVCodecContext *codec_ctx;
	AVBufferRef *hw_device_ctx;
	AVFrame *frame;
	AVPacket *pkt;

	uint8_t *extradata_copy;
	int32_t extradata_size;

	uint8_t *annexb_buf;
	int32_t annexb_cap;

	AppleHPDecodePath path;
	int vaapi_format_rejected;
	uint64_t frames_decoded;

	int convert_rgba;
	struct SwsContext *sws;
	int32_t sws_w;
	int32_t sws_h;
	enum AVPixelFormat sws_fmt;
	int sws_cs;
	int sws_full_range;

	uint8_t *rgba_buf;
	size_t rgba_cap;
};

static uint32_t read_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) |
	       ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) |
	       (uint32_t)p[3];
}

static int write_annexb(uint8_t *dst, const uint8_t *src, int32_t size)
{
	int32_t pos = 0;
	while (pos < size) {
		if (size - pos < 4) {
			return -1;
		}
		uint32_t nal_size = read_be32(src + pos);
		if (nal_size == 0 || nal_size > (uint32_t)(size - pos - 4)) {
			return -1;
		}
		dst[pos]     = 0;
		dst[pos + 1] = 0;
		dst[pos + 2] = 0;
		dst[pos + 3] = 1;
		memcpy(dst + pos + 4, src + pos + 4, nal_size);
		pos += 4 + (int32_t)nal_size;
	}
	return 0;
}

static enum AVPixelFormat normalize_yuvj(enum AVPixelFormat fmt, int *is_full_range)
{
	switch (fmt) {
	case AV_PIX_FMT_YUVJ420P:
		*is_full_range = 1;
		return AV_PIX_FMT_YUV420P;
	case AV_PIX_FMT_YUVJ422P:
		*is_full_range = 1;
		return AV_PIX_FMT_YUV422P;
	case AV_PIX_FMT_YUVJ444P:
		*is_full_range = 1;
		return AV_PIX_FMT_YUV444P;
	default:
		return fmt;
	}
}

static AppleHPColorSpace colorspace_from_av(enum AVColorSpace spc)
{
	switch (spc) {
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_SMPTE170M:
		return APPLEHP_CS_BT601;
	case AVCOL_SPC_BT2020_NCL:
	case AVCOL_SPC_BT2020_CL:
		return APPLEHP_CS_BT2020;
	case AVCOL_SPC_BT709:
	default:
		return APPLEHP_CS_BT709;
	}
}

static int sws_colorspace_from_applehp(AppleHPColorSpace cs)
{
	switch (cs) {
	case APPLEHP_CS_BT601:  return SWS_CS_ITU601;
	case APPLEHP_CS_BT2020: return SWS_CS_BT2020;
	case APPLEHP_CS_BT709:
	default:                return SWS_CS_ITU709;
	}
}

static int force_software_env(void)
{
	const char *env = getenv("APPLEHP_FORCE_SW");
	return env != NULL && env[0] != '\0' && strcmp(env, "0") != 0;
}

static int vaapi_has_vld_profile(VADisplay dpy, VAProfile target)
{
	int max_profiles = vaMaxNumProfiles(dpy);
	int max_eps = vaMaxNumEntrypoints(dpy);
	if (max_profiles <= 0 || max_eps <= 0) {
		return 0;
	}

	VAProfile *profiles = calloc((size_t)max_profiles, sizeof(*profiles));
	VAEntrypoint *eps = calloc((size_t)max_eps, sizeof(*eps));
	if (profiles == NULL || eps == NULL) {
		free(profiles);
		free(eps);
		return 0;
	}

	int supported = 0;
	int num_profiles = 0;
	if (vaQueryConfigProfiles(dpy, profiles, &num_profiles) == VA_STATUS_SUCCESS) {
		for (int i = 0; i < num_profiles; i++) {
			if (profiles[i] != target) {
				continue;
			}
			int num_eps = 0;
			if (vaQueryConfigEntrypoints(dpy, target, eps, &num_eps) == VA_STATUS_SUCCESS) {
				for (int j = 0; j < num_eps; j++) {
					if (eps[j] == VAEntrypointVLD) {
						VAConfigAttrib attr = { .type = VAConfigAttribRTFormat };
						if (vaGetConfigAttributes(dpy, target, VAEntrypointVLD, &attr, 1) == VA_STATUS_SUCCESS &&
						    attr.value != VA_ATTRIB_NOT_SUPPORTED) {
							supported = 1;
						}
						break;
					}
				}
			}
			break;
		}
	}

	free(eps);
	free(profiles);
	return supported;
}

static int vaapi_supports_stream(AVBufferRef *hw_device_ctx, int32_t codec, int32_t chroma_format)
{
	AVHWDeviceContext *dev_ctx = (AVHWDeviceContext *)hw_device_ctx->data;
	AVVAAPIDeviceContext *va_ctx = (AVVAAPIDeviceContext *)dev_ctx->hwctx;
	if (va_ctx == NULL || va_ctx->display == NULL) {
		return 0;
	}

	if (codec == APPLEHP_CODEC_HEVC) {
		if (chroma_format == 3) {
			return vaapi_has_vld_profile(va_ctx->display, VAProfileHEVCMain444);
		}
		if (chroma_format == 1 || chroma_format == 0) {
			return vaapi_has_vld_profile(va_ctx->display, VAProfileHEVCMain);
		}
		return 0;
	}
	if (codec == APPLEHP_CODEC_H264) {
		if (chroma_format == 3) {
			return 0;
		}
		return vaapi_has_vld_profile(va_ctx->display, VAProfileH264High) ||
		       vaapi_has_vld_profile(va_ctx->display, VAProfileH264Main);
	}
	return 0;
}

static enum AVPixelFormat vaapi_get_format(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts)
{
	AppleHPDecoder *dec = (AppleHPDecoder *)ctx->opaque;
	for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
		if (*p == AV_PIX_FMT_VAAPI) {
			return AV_PIX_FMT_VAAPI;
		}
	}
	if (dec != NULL) {
		dec->vaapi_format_rejected = 1;
	}
	return AV_PIX_FMT_NONE;
}

static int copy_extradata(AVCodecContext *codec_ctx, const uint8_t *extradata, int32_t extradata_size)
{
	if (extradata_size <= 0 || extradata == NULL) {
		return 0;
	}
	codec_ctx->extradata = av_mallocz((size_t)extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
	if (codec_ctx->extradata == NULL) {
		return -1;
	}
	memcpy(codec_ctx->extradata, extradata, (size_t)extradata_size);
	codec_ctx->extradata_size = extradata_size;
	return 0;
}

static int open_software_context(AppleHPDecoder *dec)
{
	AVCodecContext *ctx = avcodec_alloc_context3(dec->av_codec);
	if (ctx == NULL) {
		return -1;
	}
	ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	ctx->thread_type = FF_THREAD_SLICE;
	int cpus = av_cpu_count();
	ctx->thread_count = cpus > 8 ? 8 : (cpus > 0 ? cpus : 1);

	if (copy_extradata(ctx, dec->extradata_copy, dec->extradata_size) < 0) {
		avcodec_free_context(&ctx);
		return -1;
	}
	if (avcodec_open2(ctx, dec->av_codec, NULL) < 0) {
		avcodec_free_context(&ctx);
		return -1;
	}

	avcodec_free_context(&dec->codec_ctx);
	av_buffer_unref(&dec->hw_device_ctx);
	dec->codec_ctx = ctx;
	dec->path = APPLEHP_PATH_SOFTWARE;
	dec->vaapi_format_rejected = 0;
	return 0;
}

static int open_vaapi_context(AppleHPDecoder *dec, int32_t codec, int32_t chroma_format, const char *render_node)
{
	AVBufferRef *hwdev = NULL;
	if (av_hwdevice_ctx_create(&hwdev, AV_HWDEVICE_TYPE_VAAPI, render_node, NULL, 0) < 0) {
		return -1;
	}
	if (!vaapi_supports_stream(hwdev, codec, chroma_format)) {
		av_buffer_unref(&hwdev);
		return -1;
	}

	AVCodecContext *ctx = avcodec_alloc_context3(dec->av_codec);
	if (ctx == NULL) {
		av_buffer_unref(&hwdev);
		return -1;
	}
	ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	ctx->thread_count = 1;
	/* The frame waiting to be drawn and the one on screen. */
	ctx->extra_hw_frames = 2;
	ctx->hw_device_ctx = av_buffer_ref(hwdev);
	if (ctx->hw_device_ctx == NULL) {
		avcodec_free_context(&ctx);
		av_buffer_unref(&hwdev);
		return -1;
	}
	ctx->opaque = dec;
	ctx->get_format = vaapi_get_format;

	if (copy_extradata(ctx, dec->extradata_copy, dec->extradata_size) < 0 ||
	    avcodec_open2(ctx, dec->av_codec, NULL) < 0) {
		avcodec_free_context(&ctx);
		av_buffer_unref(&hwdev);
		return -1;
	}

	dec->hw_device_ctx = hwdev;
	dec->codec_ctx = ctx;
	dec->path = APPLEHP_PATH_VAAPI;
	dec->vaapi_format_rejected = 0;
	return 0;
}

int applehp_vaapi_hevc_profiles(const char *render_node)
{
	if (force_software_env()) {
		return 0;
	}
	av_log_set_level(AV_LOG_ERROR);

	AVBufferRef *hwdev = NULL;
	if (av_hwdevice_ctx_create(&hwdev, AV_HWDEVICE_TYPE_VAAPI, render_node, NULL, 0) < 0) {
		return 0;
	}
	int profiles = 0;
	if (vaapi_supports_stream(hwdev, APPLEHP_CODEC_HEVC, 1)) {
		profiles |= APPLEHP_VAAPI_HEVC_MAIN;
	}
	if (vaapi_supports_stream(hwdev, APPLEHP_CODEC_HEVC, 3)) {
		profiles |= APPLEHP_VAAPI_HEVC_MAIN444;
	}
	av_buffer_unref(&hwdev);
	return profiles;
}

AppleHPDecoder *applehp_decoder_create(
	int32_t codec,
	int32_t chroma_format,
	int32_t hdr,
	const uint8_t *length_prefixed_param_sets,
	int32_t param_sets_size,
	int convert_rgba,
	int allow_vaapi
)
{
	return applehp_decoder_create_with_device(
		codec, chroma_format, hdr,
		length_prefixed_param_sets, param_sets_size,
		convert_rgba, allow_vaapi, NULL
	);
}

AppleHPDecoder *applehp_decoder_create_with_device(
	int32_t codec,
	int32_t chroma_format,
	int32_t hdr,
	const uint8_t *length_prefixed_param_sets,
	int32_t param_sets_size,
	int convert_rgba,
	int allow_vaapi,
	const char *render_node
)
{
	enum AVCodecID codec_id;
	if (codec == APPLEHP_CODEC_HEVC) {
		codec_id = AV_CODEC_ID_HEVC;
	} else if (codec == APPLEHP_CODEC_H264) {
		codec_id = AV_CODEC_ID_H264;
	} else {
		return NULL;
	}

	if (param_sets_size < 0 ||
	    param_sets_size > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
	    (param_sets_size > 0 && length_prefixed_param_sets == NULL)) {
		return NULL;
	}

	av_log_set_level(AV_LOG_ERROR);

	const AVCodec *av_codec = avcodec_find_decoder(codec_id);
	if (av_codec == NULL) {
		return NULL;
	}

	AppleHPDecoder *dec = calloc(1, sizeof(*dec));
	if (dec == NULL) {
		return NULL;
	}
	dec->av_codec = av_codec;
	dec->convert_rgba = convert_rgba != 0;
	dec->sws_fmt = AV_PIX_FMT_NONE;

	dec->frame = av_frame_alloc();
	dec->pkt = av_packet_alloc();
	if (dec->frame == NULL || dec->pkt == NULL) {
		applehp_decoder_destroy(dec);
		return NULL;
	}

	if (param_sets_size > 0) {
		dec->extradata_copy = av_mallocz((size_t)param_sets_size + AV_INPUT_BUFFER_PADDING_SIZE);
		if (dec->extradata_copy == NULL) {
			applehp_decoder_destroy(dec);
			return NULL;
		}
		if (write_annexb(dec->extradata_copy, length_prefixed_param_sets, param_sets_size) < 0) {
			applehp_decoder_destroy(dec);
			return NULL;
		}
		dec->extradata_size = param_sets_size;
	}

	int try_vaapi = allow_vaapi != 0 && hdr == 0 && !force_software_env();
	if (try_vaapi && open_vaapi_context(dec, codec, chroma_format, render_node) == 0) {
		return dec;
	}

	if (open_software_context(dec) < 0) {
		applehp_decoder_destroy(dec);
		return NULL;
	}
	return dec;
}

void applehp_decoder_destroy(AppleHPDecoder *dec)
{
	if (dec == NULL) {
		return;
	}
	sws_freeContext(dec->sws);
	av_free(dec->rgba_buf);
	av_free(dec->annexb_buf);
	av_free(dec->extradata_copy);
	av_packet_free(&dec->pkt);
	av_frame_free(&dec->frame);
	avcodec_free_context(&dec->codec_ctx);
	av_buffer_unref(&dec->hw_device_ctx);
	free(dec);
}

AppleHPDecodePath applehp_decoder_path(const AppleHPDecoder *dec)
{
	if (dec == NULL) {
		return APPLEHP_PATH_SOFTWARE;
	}
	return dec->path;
}

const char *applehp_decoder_path_name(const AppleHPDecoder *dec)
{
	return applehp_decoder_path(dec) == APPLEHP_PATH_VAAPI ? "vaapi" : "software";
}

void applehp_hwframe_unref(void *hw_frame)
{
	if (hw_frame == NULL) {
		return;
	}
	AVFrame *frame = (AVFrame *)hw_frame;
	av_frame_free(&frame);
}

static int ensure_annexb_buf(AppleHPDecoder *dec, int32_t size)
{
	if (size <= 0 || size > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
		return -1;
	}
	int32_t needed = size + AV_INPUT_BUFFER_PADDING_SIZE;
	if (dec->annexb_buf == NULL || dec->annexb_cap < needed) {
		int32_t cap = needed;
		if (dec->annexb_cap > 0 && dec->annexb_cap <= INT32_MAX / 2 && dec->annexb_cap * 2 > cap) {
			cap = dec->annexb_cap * 2;
		}
		uint8_t *buf = av_malloc((size_t)cap);
		if (buf == NULL) {
			return -1;
		}
		av_free(dec->annexb_buf);
		dec->annexb_buf = buf;
		dec->annexb_cap = cap;
	}
	memset(dec->annexb_buf + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
	return 0;
}

static void extract_color_info(
	const AppleHPDecoder *dec,
	const AVFrame *frame,
	AppleHPColorSpace *out_cs,
	int *out_full_range
)
{
	enum AVColorRange range = frame->color_range != AVCOL_RANGE_UNSPECIFIED
		? frame->color_range
		: dec->codec_ctx->color_range;
	*out_full_range = (range == AVCOL_RANGE_JPEG) ? 1 : 0;

	enum AVColorSpace spc = frame->colorspace != AVCOL_SPC_UNSPECIFIED
		? frame->colorspace
		: dec->codec_ctx->colorspace;
	*out_cs = colorspace_from_av(spc);
}

static int convert_frame_to_rgba(AppleHPDecoder *dec, const AVFrame *frame)
{
	if (frame->width <= 0 || frame->height <= 0) {
		return -1;
	}

	AppleHPColorSpace cs;
	int full_range = 0;
	extract_color_info(dec, frame, &cs, &full_range);
	enum AVPixelFormat src_fmt = normalize_yuvj((enum AVPixelFormat)frame->format, &full_range);
	int sws_cs = sws_colorspace_from_applehp(cs);

	if (dec->sws == NULL ||
	    dec->sws_w != frame->width ||
	    dec->sws_h != frame->height ||
	    dec->sws_fmt != src_fmt ||
	    dec->sws_cs != sws_cs ||
	    dec->sws_full_range != full_range) {
		sws_freeContext(dec->sws);
		dec->sws = sws_getContext(
			frame->width, frame->height, src_fmt,
			frame->width, frame->height, AV_PIX_FMT_RGBA,
			SWS_FAST_BILINEAR, NULL, NULL, NULL
		);
		if (dec->sws == NULL) {
			return -1;
		}
		const int *coeffs = sws_getCoefficients(sws_cs);
		sws_setColorspaceDetails(
			dec->sws,
			coeffs, full_range,
			coeffs, 1,
			0, 1 << 16, 1 << 16
		);
		dec->sws_w = frame->width;
		dec->sws_h = frame->height;
		dec->sws_fmt = src_fmt;
		dec->sws_cs = sws_cs;
		dec->sws_full_range = full_range;
	}

	size_t stride = (size_t)frame->width * 4;
	size_t needed = stride * (size_t)frame->height;
	if (dec->rgba_buf == NULL || dec->rgba_cap < needed) {
		uint8_t *buf = av_malloc(needed);
		if (buf == NULL) {
			return -1;
		}
		av_free(dec->rgba_buf);
		dec->rgba_buf = buf;
		dec->rgba_cap = needed;
	}

	uint8_t *dst_planes[4] = { dec->rgba_buf, NULL, NULL, NULL };
	int dst_linesize[4] = { (int)stride, 0, 0, 0 };

	int out_h = sws_scale(
		dec->sws,
		(const uint8_t *const *)frame->data,
		frame->linesize,
		0,
		frame->height,
		dst_planes,
		dst_linesize
	);
	return out_h == frame->height ? 0 : -1;
}

static int drm_layers_supported(const AVDRMFrameDescriptor *desc)
{
	if (desc == NULL || desc->nb_layers <= 0 || desc->nb_layers > APPLEHP_MAX_DRM_LAYERS) {
		return 0;
	}
	if (desc->nb_layers == 1) {
		uint32_t f = desc->layers[0].format;
		return f == DRM_FORMAT_XYUV8888 || f == DRM_FORMAT_AYUV;
	}
	if (desc->nb_layers == 2) {
		return desc->layers[0].format == DRM_FORMAT_R8 &&
		       desc->layers[1].format == DRM_FORMAT_GR88;
	}
	if (desc->nb_layers == 3) {
		return desc->layers[0].format == DRM_FORMAT_R8 &&
		       desc->layers[1].format == DRM_FORMAT_R8 &&
		       desc->layers[2].format == DRM_FORMAT_R8;
	}
	return 0;
}

static int export_drm_prime(const AVFrame *va_frame, AppleHPFrame *out_frame)
{
	AVFrame *drm_frame = av_frame_alloc();
	if (drm_frame == NULL) {
		return -1;
	}
	drm_frame->format = AV_PIX_FMT_DRM_PRIME;
	if (av_hwframe_map(drm_frame, va_frame, AV_HWFRAME_MAP_READ) < 0) {
		av_frame_free(&drm_frame);
		return -1;
	}

	const AVDRMFrameDescriptor *desc = (const AVDRMFrameDescriptor *)drm_frame->data[0];
	if (!drm_layers_supported(desc)) {
		av_frame_free(&drm_frame);
		return -1;
	}

	int is_nv12 = (desc->nb_layers == 2 && desc->layers[1].format == DRM_FORMAT_GR88);
	out_frame->num_layers = desc->nb_layers;

	for (int l = 0; l < desc->nb_layers; l++) {
		const AVDRMLayerDescriptor *src_layer = &desc->layers[l];
		if (src_layer->nb_planes <= 0 || src_layer->nb_planes > APPLEHP_MAX_DRM_PLANES) {
			av_frame_free(&drm_frame);
			return -1;
		}
		AppleHPDRMLayer *dst_layer = &out_frame->layers[l];
		dst_layer->format = src_layer->format;
		if (is_nv12 && l == 1) {
			dst_layer->width = (va_frame->width + 1) / 2;
			dst_layer->height = (va_frame->height + 1) / 2;
		} else {
			dst_layer->width = va_frame->width;
			dst_layer->height = va_frame->height;
		}
		dst_layer->num_planes = src_layer->nb_planes;

		for (int p = 0; p < src_layer->nb_planes; p++) {
			int obj_idx = src_layer->planes[p].object_index;
			if (obj_idx < 0 || obj_idx >= desc->nb_objects || desc->objects[obj_idx].fd < 0) {
				av_frame_free(&drm_frame);
				return -1;
			}
			dst_layer->planes[p].fd = desc->objects[obj_idx].fd;
			dst_layer->planes[p].offset = (uint32_t)src_layer->planes[p].offset;
			dst_layer->planes[p].pitch = (uint32_t)src_layer->planes[p].pitch;
			dst_layer->planes[p].modifier = desc->objects[obj_idx].format_modifier;
		}
	}

	out_frame->is_hw = 1;
	out_frame->hw_frame = drm_frame;
	return 0;
}

/* The planes as the decoder left them, held by a reference of their own. */
static int export_planes(const AVFrame *frame, AppleHPFrame *out_frame)
{
	int full_range = out_frame->full_range;
	enum AVPixelFormat fmt = normalize_yuvj((enum AVPixelFormat)frame->format, &full_range);
	if (fmt != AV_PIX_FMT_YUV420P && fmt != AV_PIX_FMT_YUV444P) {
		return -1;
	}

	AVFrame *ref = av_frame_clone(frame);
	if (ref == NULL) {
		return -1;
	}
	for (int i = 0; i < 3; i++) {
		out_frame->planes[i] = ref->data[i];
		out_frame->strides[i] = ref->linesize[i];
	}
	out_frame->chroma_format = fmt == AV_PIX_FMT_YUV420P ? 420 : 444;
	out_frame->full_range = full_range;
	out_frame->hw_frame = ref;
	return 0;
}

static int decode_annexb_once(AppleHPDecoder *dec, int32_t size)
{
	av_packet_unref(dec->pkt);
	dec->pkt->data = dec->annexb_buf;
	dec->pkt->size = size;

	av_frame_unref(dec->frame);
	int drained = 0;
	int ret = avcodec_send_packet(dec->codec_ctx, dec->pkt);
	if (ret == AVERROR(EAGAIN)) {
		ret = avcodec_receive_frame(dec->codec_ctx, dec->frame);
		if (ret >= 0) {
			drained = 1;
			ret = avcodec_send_packet(dec->codec_ctx, dec->pkt);
		}
	}
	dec->pkt->data = NULL;
	dec->pkt->size = 0;
	if (ret < 0) {
		return -1;
	}

	if (!drained) {
		ret = avcodec_receive_frame(dec->codec_ctx, dec->frame);
		if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
			return 1;
		}
		if (ret < 0) {
			return -1;
		}
	}
	return 0;
}

AppleHPDecodeResult applehp_decoder_decode(
	AppleHPDecoder *dec,
	const uint8_t *length_prefixed_nalus,
	int32_t size,
	AppleHPFrame *out_frame
)
{
	if (dec == NULL || length_prefixed_nalus == NULL || out_frame == NULL || size <= 0) {
		return APPLEHP_DECODE_ERROR;
	}

	if (ensure_annexb_buf(dec, size) < 0) {
		return APPLEHP_DECODE_ERROR;
	}
	if (write_annexb(dec->annexb_buf, length_prefixed_nalus, size) < 0) {
		return APPLEHP_DECODE_ERROR;
	}

	int rc = decode_annexb_once(dec, size);
	if (dec->path == APPLEHP_PATH_VAAPI && dec->frames_decoded == 0 &&
	    (rc < 0 || dec->vaapi_format_rejected || (rc == 0 && dec->frame->format != AV_PIX_FMT_VAAPI))) {
		if (open_software_context(dec) < 0) {
			return APPLEHP_DECODE_ERROR;
		}
		rc = decode_annexb_once(dec, size);
	}
	if (rc > 0) {
		return APPLEHP_DECODE_NEED_MORE;
	}
	if (rc < 0) {
		return APPLEHP_DECODE_ERROR;
	}

	memset(out_frame, 0, sizeof(*out_frame));

	if (dec->path == APPLEHP_PATH_VAAPI && dec->frame->format == AV_PIX_FMT_VAAPI) {
		if (export_drm_prime(dec->frame, out_frame) < 0) {
			if (dec->frames_decoded == 0 &&
			    open_software_context(dec) == 0 &&
			    decode_annexb_once(dec, size) == 0) {
				memset(out_frame, 0, sizeof(*out_frame));
			} else {
				return APPLEHP_DECODE_ERROR;
			}
		}
	}

	out_frame->width = dec->frame->width;
	out_frame->height = dec->frame->height;
	out_frame->codec_name = avcodec_get_name(dec->codec_ctx->codec_id);
	out_frame->path_name = applehp_decoder_path_name(dec);
	extract_color_info(dec, dec->frame, &out_frame->colorspace, &out_frame->full_range);

	if (out_frame->is_hw) {
		enum AVPixelFormat sw_fmt = AV_PIX_FMT_NONE;
		if (dec->frame->hw_frames_ctx != NULL) {
			const AVHWFramesContext *fctx = (const AVHWFramesContext *)dec->frame->hw_frames_ctx->data;
			sw_fmt = fctx->sw_format;
		}
		out_frame->pix_fmt_name = sw_fmt != AV_PIX_FMT_NONE
			? av_get_pix_fmt_name(sw_fmt)
			: av_get_pix_fmt_name((enum AVPixelFormat)dec->frame->format);
	} else {
		out_frame->pix_fmt_name = av_get_pix_fmt_name((enum AVPixelFormat)dec->frame->format);
		if (dec->convert_rgba || export_planes(dec->frame, out_frame) < 0) {
			if (convert_frame_to_rgba(dec, dec->frame) < 0) {
				return APPLEHP_DECODE_ERROR;
			}
			out_frame->rgba = dec->rgba_buf;
			out_frame->rgba_stride = dec->frame->width * 4;
		}
	}

	dec->frames_decoded++;
	return APPLEHP_DECODE_OK;
}
