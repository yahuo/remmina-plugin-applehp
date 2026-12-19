/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef APPLEHP_BRIDGE_TYPES_H
#define APPLEHP_BRIDGE_TYPES_H

#include <stdint.h>

typedef const char applehp_cchar_t;
typedef const uint8_t applehp_cuint8_t;

enum {
	APPLEHP_STATE_CONNECTING           = 1,
	APPLEHP_STATE_AUTHENTICATING       = 2,
	APPLEHP_STATE_WAITING_FOR_APPROVAL = 3,
	APPLEHP_STATE_CHOOSING_SESSION     = 4,
	APPLEHP_STATE_CONNECTED            = 5,
	APPLEHP_STATE_DISCONNECTED         = 6,
	APPLEHP_STATE_AWAITING_DISPLAY     = 7,
};

enum {
	APPLEHP_CODEC_HEVC = 1,
	APPLEHP_CODEC_H264 = 2,
};

enum {
	APPLEHP_BUTTON_LEFT   = 1,
	APPLEHP_BUTTON_MIDDLE = 2,
	APPLEHP_BUTTON_RIGHT  = 4,
};

enum {
	APPLEHP_KEYBOARD_ANSI = 40,
	APPLEHP_KEYBOARD_ISO  = 41,
	APPLEHP_KEYBOARD_JIS  = 42,
};

typedef void (*applehp_state_cb)(
	void *userdata,
	int32_t state,
	int32_t error_code,
	const char *message
);

typedef void (*applehp_resize_cb)(
	void *userdata,
	int32_t width,
	int32_t height
);

typedef void (*applehp_video_format_cb)(
	void *userdata,
	int32_t codec,
	int32_t bands,
	int32_t height,
	int32_t chroma_format,
	int32_t hdr,
	const uint8_t *length_prefixed_param_sets,
	int32_t param_sets_size
);

typedef void (*applehp_video_unit_cb)(
	void *userdata,
	const uint8_t *data,
	int32_t size,
	int64_t timestamp,
	int32_t clock_rate,
	int32_t sync,
	int32_t band,
	int32_t bands,
	int64_t frame_id,
	int32_t frame_end,
	int32_t discontinuity
);

typedef void (*applehp_media_stopped_cb)(
	void *userdata,
	int32_t error_code,
	const char *message
);

/* Plain text the Mac copied, as UTF-8 without a terminating NUL. */
typedef void (*applehp_clipboard_text_cb)(
	void *userdata,
	const char *text,
	int32_t len
);

/* A PNG image the Mac copied. */
typedef void (*applehp_clipboard_png_cb)(
	void *userdata,
	const uint8_t *data,
	int32_t len
);

/* The Mac's pointer: premultiplied BGRA pixels, width * 4 bytes a row. A
 * width and height of 0 is the plain arrow. */
typedef void (*applehp_cursor_cb)(
	void *userdata,
	int32_t width,
	int32_t height,
	int32_t hotspot_x,
	int32_t hotspot_y,
	const uint8_t *pixels,
	int32_t pixels_len
);

/* The Mac hid its pointer (0), as while typing, or shows it again (1). */
typedef void (*applehp_cursor_visible_cb)(
	void *userdata,
	int32_t visible
);

/* The sound's format, before its first packet: format_id is Core Audio's
 * ('aace' for AAC-ELD) and the cookie the decoder's AudioSpecificConfig. */
typedef void (*applehp_audio_format_cb)(
	void *userdata,
	uint32_t format_id,
	int32_t sample_rate,
	int32_t channels,
	int32_t frames_per_packet,
	const uint8_t *cookie,
	int32_t cookie_len
);

typedef void (*applehp_audio_packet_cb)(
	void *userdata,
	const uint8_t *data,
	int32_t len
);

/* A file sent with applehp_drop_files() arrived (error_code 0) or did not. */
typedef void (*applehp_file_transfer_cb)(
	void *userdata,
	const char *name,
	int32_t error_code,
	const char *message
);

typedef struct AppleHPCallbacks {
	void *userdata;
	applehp_state_cb on_state;
	applehp_resize_cb on_resize;
	applehp_video_format_cb on_video_format;
	applehp_video_unit_cb on_video_unit;
	applehp_media_stopped_cb on_media_stopped;
	/* Set either to share the Mac's clipboard; both NULL leaves it off. */
	applehp_clipboard_text_cb on_clipboard_text;
	applehp_clipboard_png_cb on_clipboard_png;
	applehp_cursor_cb on_cursor;
	applehp_cursor_visible_cb on_cursor_visible;
	/* Set on_audio_packet to have the Mac send its sound; NULL leaves it off. */
	applehp_audio_format_cb on_audio_format;
	applehp_audio_packet_cb on_audio_packet;
	applehp_file_transfer_cb on_file_transfer;
} AppleHPCallbacks;

#endif /* APPLEHP_BRIDGE_TYPES_H */
