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

typedef struct AppleHPFrame {
	const uint8_t *rgba;
	int32_t rgba_stride;
	int32_t width;
	int32_t height;
	const char *codec_name;
	const char *pix_fmt_name;
} AppleHPFrame;

AppleHPDecoder *applehp_decoder_create(
	int32_t codec,
	const uint8_t *length_prefixed_param_sets,
	int32_t param_sets_size,
	int convert_rgba
);

void applehp_decoder_destroy(AppleHPDecoder *dec);

AppleHPDecodeResult applehp_decoder_decode(
	AppleHPDecoder *dec,
	const uint8_t *length_prefixed_nalus,
	int32_t size,
	AppleHPFrame *out_frame
);

#endif /* APPLEHP_DECODER_H */
