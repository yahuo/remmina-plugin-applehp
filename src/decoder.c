/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "decoder.h"
#include "bridge_types.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/cpu.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>

struct AppleHPDecoder {
	AVCodecContext *codec_ctx;
	AVFrame *frame;
	AVPacket *pkt;
	uint8_t *annexb_buf;
	int32_t annexb_cap;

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

static int sws_colorspace_from_av(enum AVColorSpace spc)
{
	switch (spc) {
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_SMPTE170M:
		return SWS_CS_ITU601;
	case AVCOL_SPC_BT2020_NCL:
	case AVCOL_SPC_BT2020_CL:
		return SWS_CS_BT2020;
	case AVCOL_SPC_BT709:
	default:
		return SWS_CS_ITU709;
	}
}

AppleHPDecoder *applehp_decoder_create(
	int32_t codec,
	const uint8_t *length_prefixed_param_sets,
	int32_t param_sets_size,
	int convert_rgba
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
	dec->convert_rgba = convert_rgba != 0;
	dec->sws_fmt = AV_PIX_FMT_NONE;

	dec->codec_ctx = avcodec_alloc_context3(av_codec);
	dec->frame = av_frame_alloc();
	dec->pkt = av_packet_alloc();
	if (dec->codec_ctx == NULL || dec->frame == NULL || dec->pkt == NULL) {
		applehp_decoder_destroy(dec);
		return NULL;
	}

	dec->codec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	dec->codec_ctx->thread_type = FF_THREAD_SLICE;
	int cpus = av_cpu_count();
	dec->codec_ctx->thread_count = cpus > 8 ? 8 : (cpus > 0 ? cpus : 1);

	if (param_sets_size > 0) {
		dec->codec_ctx->extradata = av_mallocz((size_t)param_sets_size + AV_INPUT_BUFFER_PADDING_SIZE);
		if (dec->codec_ctx->extradata == NULL) {
			applehp_decoder_destroy(dec);
			return NULL;
		}
		if (write_annexb(dec->codec_ctx->extradata, length_prefixed_param_sets, param_sets_size) < 0) {
			applehp_decoder_destroy(dec);
			return NULL;
		}
		dec->codec_ctx->extradata_size = param_sets_size;
	}

	if (avcodec_open2(dec->codec_ctx, av_codec, NULL) < 0) {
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
	av_packet_free(&dec->pkt);
	av_frame_free(&dec->frame);
	avcodec_free_context(&dec->codec_ctx);
	free(dec);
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

static int convert_frame_to_rgba(AppleHPDecoder *dec, const AVFrame *frame)
{
	if (frame->width <= 0 || frame->height <= 0) {
		return -1;
	}

	enum AVColorRange range = frame->color_range != AVCOL_RANGE_UNSPECIFIED
		? frame->color_range
		: dec->codec_ctx->color_range;
	int full_range = (range == AVCOL_RANGE_JPEG) ? 1 : 0;
	enum AVPixelFormat src_fmt = normalize_yuvj((enum AVPixelFormat)frame->format, &full_range);

	enum AVColorSpace spc = frame->colorspace != AVCOL_SPC_UNSPECIFIED
		? frame->colorspace
		: dec->codec_ctx->colorspace;
	int sws_cs = sws_colorspace_from_av(spc);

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
		return APPLEHP_DECODE_ERROR;
	}

	if (!drained) {
		ret = avcodec_receive_frame(dec->codec_ctx, dec->frame);
		if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
			return APPLEHP_DECODE_NEED_MORE;
		}
		if (ret < 0) {
			return APPLEHP_DECODE_ERROR;
		}
	}

	memset(out_frame, 0, sizeof(*out_frame));
	out_frame->width = dec->frame->width;
	out_frame->height = dec->frame->height;
	out_frame->codec_name = avcodec_get_name(dec->codec_ctx->codec_id);
	out_frame->pix_fmt_name = av_get_pix_fmt_name((enum AVPixelFormat)dec->frame->format);

	if (dec->convert_rgba) {
		if (convert_frame_to_rgba(dec, dec->frame) < 0) {
			return APPLEHP_DECODE_ERROR;
		}
		out_frame->rgba = dec->rgba_buf;
		out_frame->rgba_stride = dec->frame->width * 4;
	}

	return APPLEHP_DECODE_OK;
}
