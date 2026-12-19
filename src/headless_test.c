/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _POSIX_C_SOURCE 200809L

#include "bridge_types.h"
#include "libapplehp_bridge.h"
#include "decoder.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct TestContext {
	pthread_mutex_t mu;
	pthread_cond_t cv;
	int target_frames;
	int decoded_frames;
	int waiting_for_sync;
	int done;
	int failed;
	char error_msg[256];

	uint64_t session;
	AppleHPDecoder *decoder;

	int32_t width;
	int32_t height;
	char codec_name[32];
	char pix_fmt_name[32];
	char path_name[32];

	struct timespec first_frame_ts;
	struct timespec last_frame_ts;
} TestContext;

static double elapsed_seconds(struct timespec start, struct timespec end)
{
	return (double)(end.tv_sec - start.tv_sec) +
	       (double)(end.tv_nsec - start.tv_nsec) / 1e9;
}

static const char *state_name(int32_t state)
{
	switch (state) {
	case APPLEHP_STATE_CONNECTING:           return "connecting";
	case APPLEHP_STATE_AUTHENTICATING:       return "authenticating";
	case APPLEHP_STATE_WAITING_FOR_APPROVAL: return "waiting_for_approval";
	case APPLEHP_STATE_CHOOSING_SESSION:     return "choosing_session";
	case APPLEHP_STATE_CONNECTED:            return "connected";
	case APPLEHP_STATE_DISCONNECTED:         return "disconnected";
	case APPLEHP_STATE_AWAITING_DISPLAY:     return "awaiting_display";
	default:                                 return "unknown";
	}
}

static void on_state(void *userdata, int32_t state, int32_t error_code, const char *message)
{
	TestContext *ctx = (TestContext *)userdata;
	fprintf(stderr, "[state] %s (code=%d%s%s)\n",
		state_name(state), error_code,
		(message != NULL && message[0] != '\0') ? ", msg=" : "",
		(message != NULL && message[0] != '\0') ? message : "");

	if (state == APPLEHP_STATE_DISCONNECTED) {
		pthread_mutex_lock(&ctx->mu);
		if (!ctx->done) {
			ctx->failed = 1;
			snprintf(ctx->error_msg, sizeof(ctx->error_msg),
				"disconnected (code=%d): %s", error_code,
				message != NULL ? message : "");
			ctx->done = 1;
			pthread_cond_broadcast(&ctx->cv);
		}
		pthread_mutex_unlock(&ctx->mu);
	}
}

static void on_resize(void *userdata, int32_t width, int32_t height)
{
	(void)userdata;
	fprintf(stderr, "[rfb] framebuffer resize: %dx%d\n", width, height);
}

static void on_video_format(
	void *userdata,
	int32_t codec,
	int32_t bands,
	int32_t height,
	int32_t chroma_format,
	int32_t hdr,
	const uint8_t *param_sets,
	int32_t param_sets_size
)
{
	TestContext *ctx = (TestContext *)userdata;
	const char *cname = codec == APPLEHP_CODEC_HEVC ? "HEVC" :
	                    codec == APPLEHP_CODEC_H264 ? "H264" : "UNKNOWN";
	const char *chroma = chroma_format == 3 ? "4:4:4" :
	                     chroma_format == 2 ? "4:2:2" :
	                     chroma_format == 1 ? "4:2:0" : "other";
	fprintf(stderr, "[video] format: codec=%s bands=%d height=%d chroma=%s(%d) hdr=%d param_sets=%d bytes\n",
		cname, bands, height, chroma, chroma_format, hdr, param_sets_size);

	pthread_mutex_lock(&ctx->mu);
	applehp_decoder_destroy(ctx->decoder);
	ctx->decoder = applehp_decoder_create(codec, chroma_format, hdr, param_sets, param_sets_size, 1, 1);
	ctx->waiting_for_sync = 1;
	if (ctx->decoder == NULL) {
		ctx->failed = 1;
		snprintf(ctx->error_msg, sizeof(ctx->error_msg), "failed to create FFmpeg decoder");
		ctx->done = 1;
		pthread_cond_broadcast(&ctx->cv);
	} else {
		fprintf(stderr, "[decoder] selected path=%s\n", applehp_decoder_path_name(ctx->decoder));
	}
	pthread_mutex_unlock(&ctx->mu);
}

static void on_video_unit(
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
)
{
	(void)timestamp;
	(void)clock_rate;
	(void)band;
	(void)bands;
	(void)frame_id;
	(void)frame_end;

	TestContext *ctx = (TestContext *)userdata;
	pthread_mutex_lock(&ctx->mu);
	if (ctx->done || ctx->decoder == NULL) {
		pthread_mutex_unlock(&ctx->mu);
		return;
	}

	if (discontinuity) {
		ctx->waiting_for_sync = 1;
	}
	if (ctx->waiting_for_sync) {
		if (!sync) {
			pthread_mutex_unlock(&ctx->mu);
			return;
		}
		ctx->waiting_for_sync = 0;
	}

	AppleHPFrame frame;
	AppleHPDecodeResult res = applehp_decoder_decode(ctx->decoder, data, size, &frame);
	if (res == APPLEHP_DECODE_OK) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (ctx->decoded_frames == 0) {
			ctx->first_frame_ts = now;
			ctx->width = frame.width;
			ctx->height = frame.height;
			snprintf(ctx->codec_name, sizeof(ctx->codec_name), "%s",
				frame.codec_name != NULL ? frame.codec_name : "unknown");
			snprintf(ctx->pix_fmt_name, sizeof(ctx->pix_fmt_name), "%s",
				frame.pix_fmt_name != NULL ? frame.pix_fmt_name : "unknown");
			snprintf(ctx->path_name, sizeof(ctx->path_name), "%s",
				frame.path_name != NULL ? frame.path_name : "unknown");
			fprintf(stderr,
				"[decode] first frame: path=%s %dx%d codec=%s pix_fmt=%s cs=%d full_range=%d is_hw=%d layers=%d\n",
				ctx->path_name, frame.width, frame.height, ctx->codec_name, ctx->pix_fmt_name,
				(int)frame.colorspace, frame.full_range, frame.is_hw, frame.num_layers);
		}
		applehp_hwframe_unref(frame.hw_frame);
		ctx->last_frame_ts = now;
		ctx->decoded_frames++;

		if (ctx->decoded_frames % 25 == 0 || ctx->decoded_frames == ctx->target_frames) {
			double dt = elapsed_seconds(ctx->first_frame_ts, ctx->last_frame_ts);
			double fps = dt > 0.0 ? (double)(ctx->decoded_frames - 1) / dt : 0.0;
			fprintf(stderr, "[decode] frames=%d/%d path=%s resolution=%dx%d codec=%s pix_fmt=%s fps=%.2f\n",
				ctx->decoded_frames, ctx->target_frames, ctx->path_name,
				frame.width, frame.height, ctx->codec_name, ctx->pix_fmt_name, fps);
		}

		if (ctx->decoded_frames >= ctx->target_frames) {
			ctx->done = 1;
			pthread_cond_broadcast(&ctx->cv);
		}
	} else if (res == APPLEHP_DECODE_ERROR) {
		fprintf(stderr, "[decode] error decoding unit (%d bytes, sync=%d), requesting keyframe\n", size, sync);
		ctx->waiting_for_sync = 1;
		uint64_t sess = ctx->session;
		pthread_mutex_unlock(&ctx->mu);
		if (sess != 0) {
			applehp_request_keyframe(sess);
		}
		return;
	}

	pthread_mutex_unlock(&ctx->mu);
}

static void on_media_stopped(void *userdata, int32_t error_code, const char *message)
{
	TestContext *ctx = (TestContext *)userdata;
	fprintf(stderr, "[media] stopped (code=%d, msg=%s)\n",
		error_code, message != NULL ? message : "");

	pthread_mutex_lock(&ctx->mu);
	if (!ctx->done) {
		ctx->failed = 1;
		snprintf(ctx->error_msg, sizeof(ctx->error_msg),
			"media stopped (code=%d): %s", error_code,
			message != NULL ? message : "");
		ctx->done = 1;
		pthread_cond_broadcast(&ctx->cv);
	}
	pthread_mutex_unlock(&ctx->mu);
}

static int parse_host_port(const char *input, char *host, size_t host_cap, int32_t *port)
{
	*port = 5900;
	const char *colon = strrchr(input, ':');
	if (colon != NULL && strchr(input, ':') == colon) {
		size_t len = (size_t)(colon - input);
		if (len == 0 || len >= host_cap) {
			return -1;
		}
		memcpy(host, input, len);
		host[len] = '\0';
		long p = strtol(colon + 1, NULL, 10);
		if (p <= 0 || p > 65535) {
			return -1;
		}
		*port = (int32_t)p;
		return 0;
	}
	if (strlen(input) >= host_cap) {
		return -1;
	}
	snprintf(host, host_cap, "%s", input);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 3 || argc > 4) {
		fprintf(stderr, "Usage: %s <host[:port]> <username> [target_frames]\n", argv[0]);
		fprintf(stderr, "Password is read from APPLEHP_PASSWORD env var or one line on stdin.\n");
		return 2;
	}

	char host[256];
	int32_t port = 5900;
	if (parse_host_port(argv[1], host, sizeof(host), &port) < 0) {
		fprintf(stderr, "Invalid host:port\n");
		return 2;
	}

	const char *username = argv[2];
	int target_frames = 100;
	if (argc == 4) {
		target_frames = atoi(argv[3]);
		if (target_frames <= 0) {
			fprintf(stderr, "Invalid target_frames\n");
			return 2;
		}
	}

	char password_buf[256];
	const char *password = getenv("APPLEHP_PASSWORD");
	if (password == NULL) {
		if (fgets(password_buf, sizeof(password_buf), stdin) == NULL) {
			fprintf(stderr, "Failed to read password from stdin\n");
			return 2;
		}
		size_t n = strlen(password_buf);
		while (n > 0 && (password_buf[n - 1] == '\n' || password_buf[n - 1] == '\r')) {
			password_buf[--n] = '\0';
		}
		password = password_buf;
	}

	TestContext ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.target_frames = target_frames;
	ctx.waiting_for_sync = 1;
	pthread_mutex_init(&ctx.mu, NULL);
	pthread_cond_init(&ctx.cv, NULL);

	AppleHPCallbacks cbs;
	memset(&cbs, 0, sizeof(cbs));
	cbs.userdata = &ctx;
	cbs.on_state = on_state;
	cbs.on_resize = on_resize;
	cbs.on_video_format = on_video_format;
	cbs.on_video_unit = on_video_unit;
	cbs.on_media_stopped = on_media_stopped;

	char err_buf[256] = {0};
	fprintf(stderr, "Connecting to %s:%d as %s (target=%d frames)...\n",
		host, port, username, target_frames);
	uint64_t sess = applehp_session_create(
		host, port, username, password,
		0, 0, 0.0, 0, 0,
		(applehp_vaapi_hevc_profiles(NULL) & APPLEHP_VAAPI_HEVC_MAIN444) != 0,
		cbs, err_buf, (int32_t)sizeof(err_buf)
	);
	memset(password_buf, 0, sizeof(password_buf));
	if (sess == 0) {
		fprintf(stderr, "Failed to create session: %s\n", err_buf);
		pthread_cond_destroy(&ctx.cv);
		pthread_mutex_destroy(&ctx.mu);
		return 1;
	}

	pthread_mutex_lock(&ctx.mu);
	ctx.session = sess;
	struct timespec deadline;
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += 30;

	while (!ctx.done) {
		int wait_rc = pthread_cond_timedwait(&ctx.cv, &ctx.mu, &deadline);
		if (wait_rc == ETIMEDOUT) {
			ctx.failed = 1;
			snprintf(ctx.error_msg, sizeof(ctx.error_msg),
				"timed out after 30s (decoded %d/%d frames)",
				ctx.decoded_frames, ctx.target_frames);
			ctx.done = 1;
		}
	}
	pthread_mutex_unlock(&ctx.mu);

	applehp_session_destroy(sess);

	pthread_mutex_lock(&ctx.mu);
	applehp_decoder_destroy(ctx.decoder);
	ctx.decoder = NULL;
	int failed = ctx.failed;
	int decoded = ctx.decoded_frames;
	double dt = decoded > 1 ? elapsed_seconds(ctx.first_frame_ts, ctx.last_frame_ts) : 0.0;
	double fps = dt > 0.0 ? (double)(decoded - 1) / dt : 0.0;
	pthread_mutex_unlock(&ctx.mu);

	pthread_cond_destroy(&ctx.cv);
	pthread_mutex_destroy(&ctx.mu);

	if (failed) {
		fprintf(stderr, "FAILED: %s\n", ctx.error_msg);
		return 1;
	}

	printf("SUCCESS: decoded %d frames, path=%s, resolution=%dx%d, codec=%s, pix_fmt=%s, fps=%.2f (%.2fs)\n",
		decoded, ctx.path_name, ctx.width, ctx.height, ctx.codec_name, ctx.pix_fmt_name, fps, dt);
	return 0;
}
