/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef APPLEHP_DECODER_H
#define APPLEHP_DECODER_H

#include <stdint.h>

typedef struct AppleHPDecoder AppleHPDecoder;

typedef enum {
	APPLEHP_DECODE_OK        = 0,
	APPLEHP_DECODE_NEED_MORE = 1,
	APPLEHP_DECODE_ERROR     = -1,
} AppleHPDecodeResult;

typedef enum {
	APPLEHP_PATH_SOFTWARE = 0,
	APPLEHP_PATH_VAAPI    = 1,
} AppleHPDecodePath;

typedef enum {
	APPLEHP_CS_BT709  = 0,
	APPLEHP_CS_BT601  = 1,
	APPLEHP_CS_BT2020 = 2,
} AppleHPColorSpace;

#define APPLEHP_MAX_DRM_LAYERS 3
#define APPLEHP_MAX_DRM_PLANES 4

typedef struct AppleHPDRMPlane {
	int fd;
	uint32_t offset;
	uint32_t pitch;
	uint64_t modifier;
} AppleHPDRMPlane;

typedef struct AppleHPDRMLayer {
	uint32_t format; /* DRM fourcc */
	int32_t width;
	int32_t height;
	int num_planes;
	AppleHPDRMPlane planes[APPLEHP_MAX_DRM_PLANES];
} AppleHPDRMLayer;

typedef struct AppleHPFrame {
	int is_hw;

	/* Software path: RGBA buffer owned by decoder until next decode/destroy */
	const uint8_t *rgba;
	int32_t rgba_stride;

	/* Hardware zero-copy path, and the software path's planes: caller owns
	 * hw_frame and must call applehp_hwframe_unref() */
	void *hw_frame;
	int num_layers;
	AppleHPDRMLayer layers[APPLEHP_MAX_DRM_LAYERS];

	/* Software path without convert_rgba: 8-bit Y, U and V planes kept alive
	 * by hw_frame, and their chroma format, 420 or 444. A picture in another
	 * format comes as RGBA instead, with chroma_format 0. */
	const uint8_t *planes[3];
	int32_t strides[3];
	int chroma_format;

	int32_t width;
	int32_t height;
	AppleHPColorSpace colorspace;
	int full_range;
	const char *codec_name;
	const char *pix_fmt_name;
	const char *path_name;
} AppleHPFrame;

AppleHPDecoder *applehp_decoder_create(
	int32_t codec,
	int32_t chroma_format,
	int32_t hdr,
	const uint8_t *length_prefixed_param_sets,
	int32_t param_sets_size,
	int convert_rgba,
	int allow_vaapi
);

/* The same, decoding on the GPU of a DRM render node ("/dev/dri/renderD128")
 * so that its frames can be drawn there; NULL is the default device. */
AppleHPDecoder *applehp_decoder_create_with_device(
	int32_t codec,
	int32_t chroma_format,
	int32_t hdr,
	const uint8_t *length_prefixed_param_sets,
	int32_t param_sets_size,
	int convert_rgba,
	int allow_vaapi,
	const char *render_node
);

enum {
	APPLEHP_VAAPI_HEVC_MAIN    = 1 << 0, /* 8-bit 4:2:0 */
	APPLEHP_VAAPI_HEVC_MAIN444 = 1 << 1, /* 8-bit 4:4:4 */
};

/* The HEVC profiles the VAAPI driver of a DRM render node decodes, as a mask
 * of the above; NULL is the default device. 0 without VAAPI. */
int applehp_vaapi_hevc_profiles(const char *render_node);

void applehp_decoder_destroy(AppleHPDecoder *dec);

AppleHPDecodePath applehp_decoder_path(const AppleHPDecoder *dec);
const char *applehp_decoder_path_name(const AppleHPDecoder *dec);

AppleHPDecodeResult applehp_decoder_decode(
	AppleHPDecoder *dec,
	const uint8_t *length_prefixed_nalus,
	int32_t size,
	AppleHPFrame *out_frame
);

void applehp_hwframe_unref(void *hw_frame);

#endif /* APPLEHP_DECODER_H */
