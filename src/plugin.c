/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _POSIX_C_SOURCE 200809L

#include "bridge_types.h"
#include "libapplehp_bridge.h"
#include "decoder.h"
#include "keymap.h"

#include <epoxy/gl.h>
#include <gmodule.h>
#include <gtk/gtk.h>
#include <math.h>
#include <pthread.h>
#include <remmina/plugin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APPLEHP_PLUGIN_NAME        "APPLEHP"
#define APPLEHP_PLUGIN_DESCRIPTION "Apple Screen Sharing (High Performance HEVC)"
#define APPLEHP_PLUGIN_VERSION     "0.1.0"
#define APPLEHP_DEFAULT_PORT       5900
#define APPLEHP_MAX_PRESSED_KEYS   32

static RemminaPluginService *remmina_plugin_service = NULL;

typedef struct PressedKey {
	int32_t mac_code;
	uint32_t keysym;
} PressedKey;

typedef struct AppleHPPluginData {
	RemminaProtocolWidget *gp;
	GtkWidget *event_box;
	GtkWidget *gl_area;

	/* OpenGL state (GTK main thread only) */
	GLuint program;
	GLuint vao;
	GLuint texture;
	GLint loc_tex;
	int32_t tex_w;
	int32_t tex_h;
	gboolean gl_ready;

	/* Rendered letterbox rect in logical widget coordinates (GTK main thread only) */
	double view_x;
	double view_y;
	double view_w;
	double view_h;

	/* Input tracking (GTK main thread only) */
	int32_t button_mask;
	uint32_t last_click_time;
	guint last_click_button;
	double last_click_x;
	double last_click_y;
	int32_t click_count;
	PressedKey pressed_keys[APPLEHP_MAX_PRESSED_KEYS];
	int pressed_count;

	/* Decoder (video callback thread only; destroyed after session_destroy) */
	AppleHPDecoder *decoder;
	int waiting_for_sync;
	int consecutive_errors;

	/* Auth prompt worker thread (used only if password is missing from profile) */
	pthread_t auth_thread;
	gboolean auth_thread_started;

	/* Session & cross-thread state protected by lock */
	pthread_mutex_t lock;
	uint64_t session;
	uint8_t *rgba_buf;
	size_t rgba_cap;
	int32_t frame_w;
	int32_t frame_h;
	int32_t fb_w;
	int32_t fb_h;
	gboolean frame_dirty;

	guint render_idle_id;
	guint state_idle_id;
	gboolean pending_connected;
	gboolean pending_disconnected;
	gboolean pending_error;
	char pending_error_msg[256];

	gboolean closing;
	gboolean closed_signaled;
} AppleHPPluginData;

#define GET_PLUGIN_DATA(gp) ((AppleHPPluginData *)g_object_get_data(G_OBJECT(gp), "plugin-data"))

static const char *VERTEX_SHADER_BODY =
	"out vec2 v_uv;\n"
	"void main() {\n"
	"    vec2 pos[3] = vec2[3](\n"
	"        vec2(-1.0, -1.0),\n"
	"        vec2( 3.0, -1.0),\n"
	"        vec2(-1.0,  3.0)\n"
	"    );\n"
	"    vec2 uv[3] = vec2[3](\n"
	"        vec2(0.0,  1.0),\n"
	"        vec2(2.0,  1.0),\n"
	"        vec2(0.0, -1.0)\n"
	"    );\n"
	"    gl_Position = vec4(pos[gl_VertexID], 0.0, 1.0);\n"
	"    v_uv = uv[gl_VertexID];\n"
	"}\n";

static const char *FRAGMENT_SHADER_BODY =
	"in vec2 v_uv;\n"
	"out vec4 frag_color;\n"
	"uniform sampler2D u_tex;\n"
	"void main() {\n"
	"    frag_color = vec4(texture(u_tex, v_uv).rgb, 1.0);\n"
	"}\n";

static GLuint compile_shader(GLenum type, const char *prefix, const char *body)
{
	GLuint shader = glCreateShader(type);
	const GLchar *sources[2] = { prefix, body };
	glShaderSource(shader, 2, sources, NULL);
	glCompileShader(shader);

	GLint ok = GL_FALSE;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (ok != GL_TRUE) {
		char log[512];
		glGetShaderInfoLog(shader, (GLsizei)sizeof(log), NULL, log);
		remmina_plugin_service->_remmina_warning(__func__, "APPLEHP shader compile error: %s", log);
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

static void on_gl_realize(GtkGLArea *area, gpointer user_data)
{
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	gtk_gl_area_make_current(area);
	if (gtk_gl_area_get_error(area) != NULL) {
		return;
	}

	gboolean use_es = gtk_gl_area_get_use_es(area);
	const char *v_prefix = use_es ? "#version 300 es\n" : "#version 150 core\n";
	const char *f_prefix = use_es ? "#version 300 es\nprecision mediump float;\n" : "#version 150 core\n";

	GLuint vs = compile_shader(GL_VERTEX_SHADER, v_prefix, VERTEX_SHADER_BODY);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, f_prefix, FRAGMENT_SHADER_BODY);
	if (vs == 0 || fs == 0) {
		if (vs != 0) glDeleteShader(vs);
		if (fs != 0) glDeleteShader(fs);
		return;
	}

	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glLinkProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);

	GLint linked = GL_FALSE;
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	if (linked != GL_TRUE) {
		char log[512];
		glGetProgramInfoLog(prog, (GLsizei)sizeof(log), NULL, log);
		remmina_plugin_service->_remmina_warning(__func__, "APPLEHP shader link error: %s", log);
		glDeleteProgram(prog);
		return;
	}

	glGenVertexArrays(1, &data->vao);
	glGenTextures(1, &data->texture);
	glBindTexture(GL_TEXTURE_2D, data->texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, 0);

	data->program = prog;
	data->loc_tex = glGetUniformLocation(prog, "u_tex");
	data->tex_w = 0;
	data->tex_h = 0;
	data->gl_ready = TRUE;
}

static void on_gl_unrealize(GtkGLArea *area, gpointer user_data)
{
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	gtk_gl_area_make_current(area);
	if (gtk_gl_area_get_error(area) != NULL) {
		data->gl_ready = FALSE;
		return;
	}

	if (data->texture != 0) {
		glDeleteTextures(1, &data->texture);
		data->texture = 0;
	}
	if (data->vao != 0) {
		glDeleteVertexArrays(1, &data->vao);
		data->vao = 0;
	}
	if (data->program != 0) {
		glDeleteProgram(data->program);
		data->program = 0;
	}
	data->tex_w = 0;
	data->tex_h = 0;
	data->gl_ready = FALSE;
}

static gboolean on_gl_render(GtkGLArea *area, GdkGLContext *context, gpointer user_data)
{
	(void)context;
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;

	int scale = gtk_widget_get_scale_factor(GTK_WIDGET(area));
	if (scale < 1) {
		scale = 1;
	}
	int alloc_w = gtk_widget_get_allocated_width(GTK_WIDGET(area));
	int alloc_h = gtk_widget_get_allocated_height(GTK_WIDGET(area));
	int fb_px_w = alloc_w * scale;
	int fb_px_h = alloc_h * scale;

	glViewport(0, 0, fb_px_w, fb_px_h);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	if (!data->gl_ready) {
		return TRUE;
	}

	pthread_mutex_lock(&data->lock);
	if (data->frame_dirty && data->rgba_buf != NULL && data->frame_w > 0 && data->frame_h > 0) {
		glBindTexture(GL_TEXTURE_2D, data->texture);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		if (data->tex_w != data->frame_w || data->tex_h != data->frame_h) {
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
				data->frame_w, data->frame_h, 0,
				GL_RGBA, GL_UNSIGNED_BYTE, data->rgba_buf);
			data->tex_w = data->frame_w;
			data->tex_h = data->frame_h;
		} else {
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
				data->frame_w, data->frame_h,
				GL_RGBA, GL_UNSIGNED_BYTE, data->rgba_buf);
		}
		glBindTexture(GL_TEXTURE_2D, 0);
		data->frame_dirty = FALSE;
	}
	pthread_mutex_unlock(&data->lock);

	if (data->tex_w <= 0 || data->tex_h <= 0 || alloc_w <= 0 || alloc_h <= 0) {
		return TRUE;
	}

	double src_aspect = (double)data->tex_w / (double)data->tex_h;
	double dst_aspect = (double)alloc_w / (double)alloc_h;
	double vw, vh, vx, vy;
	if (dst_aspect > src_aspect) {
		vh = (double)alloc_h;
		vw = vh * src_aspect;
		vx = ((double)alloc_w - vw) * 0.5;
		vy = 0.0;
	} else {
		vw = (double)alloc_w;
		vh = vw / src_aspect;
		vx = 0.0;
		vy = ((double)alloc_h - vh) * 0.5;
	}

	data->view_x = vx;
	data->view_y = vy;
	data->view_w = vw;
	data->view_h = vh;

	/* OpenGL viewport origin is bottom-left; GTK coordinates are top-left */
	GLint gl_x = (GLint)llround(vx * scale);
	GLint gl_w = (GLint)llround(vw * scale);
	GLint gl_h = (GLint)llround(vh * scale);
	GLint gl_y = fb_px_h - (GLint)llround((vy + vh) * scale);

	glViewport(gl_x, gl_y, gl_w, gl_h);
	glUseProgram(data->program);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, data->texture);
	glUniform1i(data->loc_tex, 0);
	glBindVertexArray(data->vao);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glBindVertexArray(0);
	glBindTexture(GL_TEXTURE_2D, 0);
	glUseProgram(0);

	return TRUE;
}

static gboolean on_frame_idle(gpointer user_data)
{
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	pthread_mutex_lock(&data->lock);
	data->render_idle_id = 0;
	gboolean closing = data->closing;
	int32_t fw = data->frame_w;
	int32_t fh = data->frame_h;
	pthread_mutex_unlock(&data->lock);

	if (closing) {
		return G_SOURCE_REMOVE;
	}

	if (fw > 0 && fh > 0) {
		if (remmina_plugin_service->protocol_plugin_get_width(data->gp) != fw ||
		    remmina_plugin_service->protocol_plugin_get_height(data->gp) != fh) {
			remmina_plugin_service->protocol_plugin_set_width(data->gp, fw);
			remmina_plugin_service->protocol_plugin_set_height(data->gp, fh);
		}
	}

	if (data->gl_area != NULL && gtk_widget_get_realized(data->gl_area)) {
		gtk_gl_area_queue_render(GTK_GL_AREA(data->gl_area));
	}
	return G_SOURCE_REMOVE;
}

static gboolean on_state_idle(gpointer user_data)
{
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;

	pthread_mutex_lock(&data->lock);
	data->state_idle_id = 0;
	gboolean closing = data->closing;
	gboolean connected = data->pending_connected;
	gboolean disconnected = data->pending_disconnected;
	gboolean has_error = data->pending_error;
	char err_msg[256];
	memcpy(err_msg, data->pending_error_msg, sizeof(err_msg));
	data->pending_connected = FALSE;
	data->pending_disconnected = FALSE;
	data->pending_error = FALSE;
	data->pending_error_msg[0] = '\0';
	pthread_mutex_unlock(&data->lock);

	if (closing) {
		return G_SOURCE_REMOVE;
	}

	if (connected) {
		remmina_plugin_service->protocol_plugin_signal_connection_opened(data->gp);
		if (data->event_box != NULL) {
			gtk_widget_grab_focus(data->event_box);
		}
	}

	if (has_error && err_msg[0] != '\0') {
		remmina_plugin_service->protocol_plugin_set_error(data->gp, "%s", err_msg);
	}

	if (disconnected && !data->closed_signaled) {
		data->closed_signaled = TRUE;
		remmina_plugin_service->protocol_plugin_signal_connection_closed(data->gp);
	}

	return G_SOURCE_REMOVE;
}

static void schedule_state_idle_locked(AppleHPPluginData *data)
{
	if (!data->closing && data->state_idle_id == 0) {
		data->state_idle_id = g_idle_add(on_state_idle, data);
	}
}

/* Go bridge callbacks (called from Go goroutines) */

static void bridge_on_state(void *userdata, int32_t state, int32_t error_code, const char *message)
{
	AppleHPPluginData *data = (AppleHPPluginData *)userdata;
	pthread_mutex_lock(&data->lock);
	if (data->closing) {
		pthread_mutex_unlock(&data->lock);
		return;
	}

	if (state == APPLEHP_STATE_CONNECTED) {
		data->pending_connected = TRUE;
		schedule_state_idle_locked(data);
	} else if (state == APPLEHP_STATE_DISCONNECTED) {
		data->pending_disconnected = TRUE;
		if (error_code != 0) {
			data->pending_error = TRUE;
			if (message != NULL && message[0] != '\0') {
				snprintf(data->pending_error_msg, sizeof(data->pending_error_msg), "%s", message);
			} else {
				snprintf(data->pending_error_msg, sizeof(data->pending_error_msg),
					"Connection closed (error %d)", error_code);
			}
		}
		schedule_state_idle_locked(data);
	}
	pthread_mutex_unlock(&data->lock);
}

static void bridge_on_resize(void *userdata, int32_t width, int32_t height)
{
	AppleHPPluginData *data = (AppleHPPluginData *)userdata;
	pthread_mutex_lock(&data->lock);
	data->fb_w = width;
	data->fb_h = height;
	pthread_mutex_unlock(&data->lock);
}

static void bridge_on_video_format(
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
	(void)bands;
	(void)height;
	(void)chroma_format;
	(void)hdr;

	AppleHPPluginData *data = (AppleHPPluginData *)userdata;
	applehp_decoder_destroy(data->decoder);
	data->decoder = applehp_decoder_create(codec, param_sets, param_sets_size, 1);
	data->waiting_for_sync = 1;
	data->consecutive_errors = 0;

	if (data->decoder == NULL) {
		pthread_mutex_lock(&data->lock);
		if (!data->closing) {
			data->pending_error = TRUE;
			snprintf(data->pending_error_msg, sizeof(data->pending_error_msg),
				"Failed to initialize HEVC software decoder");
			schedule_state_idle_locked(data);
		}
		pthread_mutex_unlock(&data->lock);
	}
}

static void bridge_on_video_unit(
	void *userdata,
	const uint8_t *unit_data,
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

	AppleHPPluginData *data = (AppleHPPluginData *)userdata;
	if (data->decoder == NULL) {
		return;
	}

	if (discontinuity) {
		data->waiting_for_sync = 1;
	}
	if (data->waiting_for_sync) {
		if (!sync) {
			return;
		}
		data->waiting_for_sync = 0;
	}

	AppleHPFrame frame;
	AppleHPDecodeResult res = applehp_decoder_decode(data->decoder, unit_data, size, &frame);
	if (res == APPLEHP_DECODE_OK && frame.rgba != NULL && frame.width > 0 && frame.height > 0) {
		data->consecutive_errors = 0;
		size_t bytes = (size_t)frame.rgba_stride * (size_t)frame.height;

		pthread_mutex_lock(&data->lock);
		if (!data->closing) {
			if (data->rgba_buf == NULL || data->rgba_cap < bytes) {
				uint8_t *buf = malloc(bytes);
				if (buf != NULL) {
					free(data->rgba_buf);
					data->rgba_buf = buf;
					data->rgba_cap = bytes;
				}
			}
			if (data->rgba_buf != NULL && data->rgba_cap >= bytes) {
				memcpy(data->rgba_buf, frame.rgba, bytes);
				data->frame_w = frame.width;
				data->frame_h = frame.height;
				data->frame_dirty = TRUE;
				if (data->render_idle_id == 0) {
					data->render_idle_id = g_idle_add(on_frame_idle, data);
				}
			}
		}
		pthread_mutex_unlock(&data->lock);
	} else if (res == APPLEHP_DECODE_ERROR) {
		data->consecutive_errors++;
		data->waiting_for_sync = 1;
		if (data->consecutive_errors <= 5) {
			pthread_mutex_lock(&data->lock);
			uint64_t sess = data->session;
			pthread_mutex_unlock(&data->lock);
			if (sess != 0) {
				applehp_request_keyframe(sess);
			}
		}
	}
}

static void bridge_on_media_stopped(void *userdata, int32_t error_code, const char *message)
{
	AppleHPPluginData *data = (AppleHPPluginData *)userdata;
	pthread_mutex_lock(&data->lock);
	if (!data->closing) {
		data->pending_error = TRUE;
		data->pending_disconnected = TRUE;
		if (message != NULL && message[0] != '\0') {
			snprintf(data->pending_error_msg, sizeof(data->pending_error_msg),
				"High Performance stream stopped: %s", message);
		} else {
			snprintf(data->pending_error_msg, sizeof(data->pending_error_msg),
				"High Performance stream stopped (code %d)", error_code);
		}
		schedule_state_idle_locked(data);
	}
	pthread_mutex_unlock(&data->lock);
}

/* Coordinate conversion & input handlers (GTK main thread) */

static gboolean widget_to_remote(AppleHPPluginData *data, double wx, double wy, int32_t *rx, int32_t *ry)
{
	pthread_mutex_lock(&data->lock);
	int32_t rw = data->fb_w > 0 ? data->fb_w : data->frame_w;
	int32_t rh = data->fb_h > 0 ? data->fb_h : data->frame_h;
	pthread_mutex_unlock(&data->lock);

	if (rw <= 0 || rh <= 0 || data->view_w <= 0.0 || data->view_h <= 0.0) {
		return FALSE;
	}

	double nx = (wx - data->view_x) / data->view_w;
	double ny = (wy - data->view_y) / data->view_h;
	if (nx < 0.0) nx = 0.0;
	if (nx > 1.0) nx = 1.0;
	if (ny < 0.0) ny = 0.0;
	if (ny > 1.0) ny = 1.0;

	int32_t x = (int32_t)llround(nx * (double)(rw - 1));
	int32_t y = (int32_t)llround(ny * (double)(rh - 1));
	if (x < 0) x = 0;
	if (x >= rw) x = rw - 1;
	if (y < 0) y = 0;
	if (y >= rh) y = rh - 1;

	*rx = x;
	*ry = y;
	return TRUE;
}

static uint64_t current_session(AppleHPPluginData *data)
{
	pthread_mutex_lock(&data->lock);
	uint64_t sess = data->session;
	pthread_mutex_unlock(&data->lock);
	return sess;
}

static int32_t gdk_button_to_mask(guint button)
{
	switch (button) {
	case 1: return APPLEHP_BUTTON_LEFT;
	case 2: return APPLEHP_BUTTON_MIDDLE;
	case 3: return APPLEHP_BUTTON_RIGHT;
	default: return 0;
	}
}

static gboolean on_motion_event(GtkWidget *widget, GdkEventMotion *event, gpointer user_data)
{
	(void)widget;
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	uint64_t sess = current_session(data);
	int32_t rx, ry;
	if (sess != 0 && widget_to_remote(data, event->x, event->y, &rx, &ry)) {
		applehp_send_pointer(sess, rx, ry, data->button_mask, 0);
	}
	return TRUE;
}

static gboolean on_button_event(GtkWidget *widget, GdkEventButton *event, gpointer user_data)
{
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;

	if (event->type == GDK_2BUTTON_PRESS || event->type == GDK_3BUTTON_PRESS) {
		return TRUE;
	}

	if (event->type == GDK_BUTTON_PRESS) {
		gtk_widget_grab_focus(widget);
	}

	int32_t bit = gdk_button_to_mask(event->button);
	if (bit == 0) {
		return FALSE;
	}

	int32_t click_count = 0;
	if (event->type == GDK_BUTTON_PRESS) {
		data->button_mask |= bit;
		double dx = fabs(event->x - data->last_click_x);
		double dy = fabs(event->y - data->last_click_y);
		if (event->button == data->last_click_button &&
		    (event->time - data->last_click_time) <= 400 &&
		    dx <= 5.0 && dy <= 5.0) {
			data->click_count = data->click_count < 3 ? data->click_count + 1 : 1;
		} else {
			data->click_count = 1;
		}
		data->last_click_time = event->time;
		data->last_click_button = event->button;
		data->last_click_x = event->x;
		data->last_click_y = event->y;
		click_count = data->click_count;
	} else if (event->type == GDK_BUTTON_RELEASE) {
		data->button_mask &= ~bit;
		click_count = 0;
	} else {
		return FALSE;
	}

	uint64_t sess = current_session(data);
	int32_t rx, ry;
	if (sess != 0 && widget_to_remote(data, event->x, event->y, &rx, &ry)) {
		applehp_send_pointer(sess, rx, ry, data->button_mask, click_count);
	}
	return TRUE;
}

static gboolean on_scroll_event(GtkWidget *widget, GdkEventScroll *event, gpointer user_data)
{
	(void)widget;
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	uint64_t sess = current_session(data);
	int32_t rx, ry;
	if (sess == 0 || !widget_to_remote(data, event->x, event->y, &rx, &ry)) {
		return TRUE;
	}

	double dx = 0.0;
	double dy = 0.0;
	switch (event->direction) {
	case GDK_SCROLL_UP:
		dy = 30.0;
		break;
	case GDK_SCROLL_DOWN:
		dy = -30.0;
		break;
	case GDK_SCROLL_LEFT:
		dx = 30.0;
		break;
	case GDK_SCROLL_RIGHT:
		dx = -30.0;
		break;
	case GDK_SCROLL_SMOOTH:
		dx = -event->delta_x * 30.0;
		dy = -event->delta_y * 30.0;
		break;
	default:
		return FALSE;
	}

	if (dx != 0.0 || dy != 0.0) {
		applehp_send_scroll(sess, rx, ry, dx, dy);
	}
	return TRUE;
}

static void track_pressed_key(AppleHPPluginData *data, int32_t mac_code, uint32_t keysym, gboolean down)
{
	for (int i = 0; i < data->pressed_count; i++) {
		gboolean match = (mac_code >= 0 && data->pressed_keys[i].mac_code == mac_code) ||
		                 (mac_code < 0 && data->pressed_keys[i].mac_code < 0 && data->pressed_keys[i].keysym == keysym);
		if (match) {
			if (!down) {
				data->pressed_keys[i] = data->pressed_keys[data->pressed_count - 1];
				data->pressed_count--;
			}
			return;
		}
	}
	if (down && data->pressed_count < APPLEHP_MAX_PRESSED_KEYS) {
		data->pressed_keys[data->pressed_count].mac_code = mac_code;
		data->pressed_keys[data->pressed_count].keysym = keysym;
		data->pressed_count++;
	}
}

static gboolean on_key_event(GtkWidget *widget, GdkEventKey *event, gpointer user_data)
{
	(void)widget;
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	uint64_t sess = current_session(data);
	if (sess == 0) {
		return FALSE;
	}

	gboolean down = (event->type == GDK_KEY_PRESS);
	int32_t mac_code = applehp_gdk_keycode_to_mac(event->hardware_keycode);
	uint32_t keysym = event->keyval;

	track_pressed_key(data, mac_code, keysym, down);
	if (mac_code >= 0) {
		applehp_send_keycode(sess, mac_code, APPLEHP_KEYBOARD_ANSI, (int32_t)keysym, down ? 1 : 0);
	} else {
		applehp_send_key(sess, (int32_t)keysym, down ? 1 : 0);
	}
	return TRUE;
}

static gboolean on_focus_out_event(GtkWidget *widget, GdkEventFocus *event, gpointer user_data)
{
	(void)widget;
	(void)event;
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	uint64_t sess = current_session(data);
	if (sess != 0) {
		for (int i = 0; i < data->pressed_count; i++) {
			PressedKey k = data->pressed_keys[i];
			if (k.mac_code >= 0) {
				applehp_send_keycode(sess, k.mac_code, APPLEHP_KEYBOARD_ANSI, (int32_t)k.keysym, 0);
			} else {
				applehp_send_key(sess, (int32_t)k.keysym, 0);
			}
		}
	}
	data->pressed_count = 0;
	return FALSE;
}

/* Session startup */

static gboolean start_session_with_creds(
	AppleHPPluginData *data,
	const char *host,
	int32_t port,
	const char *username,
	const char *password,
	gboolean on_main_thread
)
{
	AppleHPCallbacks cbs;
	memset(&cbs, 0, sizeof(cbs));
	cbs.userdata = data;
	cbs.on_state = bridge_on_state;
	cbs.on_resize = bridge_on_resize;
	cbs.on_video_format = bridge_on_video_format;
	cbs.on_video_unit = bridge_on_video_unit;
	cbs.on_media_stopped = bridge_on_media_stopped;

	char err_buf[256] = {0};
	uint64_t sess = applehp_session_create(
		host, port,
		username != NULL ? username : "",
		password != NULL ? password : "",
		cbs, err_buf, (int32_t)sizeof(err_buf)
	);
	if (sess == 0) {
		if (on_main_thread) {
			remmina_plugin_service->protocol_plugin_set_error(
				data->gp,
				"Failed to start session: %s",
				err_buf[0] != '\0' ? err_buf : "unknown error"
			);
		} else {
			pthread_mutex_lock(&data->lock);
			if (!data->closing) {
				data->pending_error = TRUE;
				data->pending_disconnected = TRUE;
				snprintf(data->pending_error_msg, sizeof(data->pending_error_msg),
					"Failed to start session: %s", err_buf[0] != '\0' ? err_buf : "unknown error");
				schedule_state_idle_locked(data);
			}
			pthread_mutex_unlock(&data->lock);
		}
		return FALSE;
	}

	pthread_mutex_lock(&data->lock);
	if (data->closing) {
		pthread_mutex_unlock(&data->lock);
		applehp_session_destroy(sess);
		return FALSE;
	}
	data->session = sess;
	pthread_mutex_unlock(&data->lock);
	return TRUE;
}

typedef struct AuthThreadArgs {
	AppleHPPluginData *data;
	char *host;
	int32_t port;
	char *default_user;
} AuthThreadArgs;

static void *auth_and_connect_thread(void *arg)
{
	AuthThreadArgs *a = (AuthThreadArgs *)arg;
	AppleHPPluginData *data = a->data;

	gint ret = remmina_plugin_service->protocol_plugin_init_auth(
		data->gp,
		REMMINA_MESSAGE_PANEL_FLAG_USERNAME | REMMINA_MESSAGE_PANEL_FLAG_SAVEPASSWORD,
		"Enter macOS Screen Sharing credentials",
		a->default_user != NULL ? a->default_user : "",
		NULL,
		NULL,
		NULL
	);

	pthread_mutex_lock(&data->lock);
	gboolean closing = data->closing;
	pthread_mutex_unlock(&data->lock);

	if (!closing && ret == GTK_RESPONSE_OK) {
		gchar *user = remmina_plugin_service->protocol_plugin_init_get_username(data->gp);
		gchar *pass = remmina_plugin_service->protocol_plugin_init_get_password(data->gp);
		if (remmina_plugin_service->protocol_plugin_init_get_savepassword(data->gp)) {
			remmina_plugin_service->protocol_plugin_init_save_cred(data->gp);
		}
		start_session_with_creds(data, a->host, a->port, user, pass, FALSE);
		if (pass != NULL) {
			memset(pass, 0, strlen(pass));
			g_free(pass);
		}
		g_free(user);
	} else {
		pthread_mutex_lock(&data->lock);
		if (!data->closing) {
			data->pending_disconnected = TRUE;
			schedule_state_idle_locked(data);
		}
		pthread_mutex_unlock(&data->lock);
	}

	g_free(a->host);
	g_free(a->default_user);
	g_free(a);
	return NULL;
}

/* Remmina protocol plugin lifecycle */

static void applehp_data_free(gpointer ptr)
{
	AppleHPPluginData *data = (AppleHPPluginData *)ptr;
	if (data == NULL) {
		return;
	}
	applehp_decoder_destroy(data->decoder);
	data->decoder = NULL;
	free(data->rgba_buf);
	data->rgba_buf = NULL;
	pthread_mutex_destroy(&data->lock);
	g_free(data);
}

static void applehp_plugin_init(RemminaProtocolWidget *gp)
{
	AppleHPPluginData *data = g_new0(AppleHPPluginData, 1);
	data->gp = gp;
	data->waiting_for_sync = 1;
	pthread_mutex_init(&data->lock, NULL);
	g_object_set_data_full(G_OBJECT(gp), "plugin-data", data, applehp_data_free);

	data->event_box = gtk_event_box_new();
	gtk_event_box_set_visible_window(GTK_EVENT_BOX(data->event_box), TRUE);
	gtk_widget_set_hexpand(data->event_box, TRUE);
	gtk_widget_set_vexpand(data->event_box, TRUE);
	gtk_widget_set_can_focus(data->event_box, TRUE);
	gtk_widget_add_events(
		data->event_box,
		GDK_POINTER_MOTION_MASK |
		GDK_BUTTON_PRESS_MASK |
		GDK_BUTTON_RELEASE_MASK |
		GDK_KEY_PRESS_MASK |
		GDK_KEY_RELEASE_MASK |
		GDK_SCROLL_MASK |
		GDK_SMOOTH_SCROLL_MASK |
		GDK_FOCUS_CHANGE_MASK
	);

	data->gl_area = gtk_gl_area_new();
	gtk_gl_area_set_required_version(GTK_GL_AREA(data->gl_area), 3, 2);
	gtk_gl_area_set_auto_render(GTK_GL_AREA(data->gl_area), TRUE);
	gtk_widget_set_hexpand(data->gl_area, TRUE);
	gtk_widget_set_vexpand(data->gl_area, TRUE);

	g_signal_connect(data->gl_area, "realize", G_CALLBACK(on_gl_realize), data);
	g_signal_connect(data->gl_area, "unrealize", G_CALLBACK(on_gl_unrealize), data);
	g_signal_connect(data->gl_area, "render", G_CALLBACK(on_gl_render), data);

	gtk_container_add(GTK_CONTAINER(data->event_box), data->gl_area);
	gtk_container_add(GTK_CONTAINER(gp), data->event_box);
	gtk_widget_show_all(data->event_box);
}

static gboolean applehp_plugin_open_connection(RemminaProtocolWidget *gp)
{
	AppleHPPluginData *data = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);

	remmina_plugin_service->protocol_plugin_set_expand(gp, TRUE);
	remmina_plugin_service->protocol_plugin_register_hostkey(gp, data->event_box);

	g_signal_connect(data->event_box, "motion-notify-event", G_CALLBACK(on_motion_event), data);
	g_signal_connect(data->event_box, "button-press-event", G_CALLBACK(on_button_event), data);
	g_signal_connect(data->event_box, "button-release-event", G_CALLBACK(on_button_event), data);
	g_signal_connect(data->event_box, "scroll-event", G_CALLBACK(on_scroll_event), data);
	g_signal_connect(data->event_box, "key-press-event", G_CALLBACK(on_key_event), data);
	g_signal_connect(data->event_box, "key-release-event", G_CALLBACK(on_key_event), data);
	g_signal_connect(data->event_box, "focus-out-event", G_CALLBACK(on_focus_out_event), data);

	const gchar *raw_server = remmina_plugin_service->file_get_string(remminafile, "server");
	if (raw_server == NULL || raw_server[0] == '\0') {
		remmina_plugin_service->protocol_plugin_set_error(gp, "Server address is required");
		return FALSE;
	}

	gchar *host = NULL;
	gint port = APPLEHP_DEFAULT_PORT;
	remmina_plugin_service->get_server_port(raw_server, APPLEHP_DEFAULT_PORT, &host, &port);
	if (host == NULL || host[0] == '\0') {
		g_free(host);
		remmina_plugin_service->protocol_plugin_set_error(gp, "Invalid server address");
		return FALSE;
	}

	const gchar *username = remmina_plugin_service->file_get_string(remminafile, "username");
	gchar *password = remmina_plugin_service->file_get_secret(remminafile, "password");

	if (username != NULL && username[0] != '\0' && password != NULL && password[0] != '\0') {
		gboolean ok = start_session_with_creds(data, host, (int32_t)port, username, password, TRUE);
		memset(password, 0, strlen(password));
		g_free(password);
		g_free(host);
		return ok;
	}

	if (password != NULL) {
		memset(password, 0, strlen(password));
		g_free(password);
	}

	AuthThreadArgs *args = g_new0(AuthThreadArgs, 1);
	args->data = data;
	args->host = host;
	args->port = (int32_t)port;
	args->default_user = username != NULL ? g_strdup(username) : NULL;

	if (pthread_create(&data->auth_thread, NULL, auth_and_connect_thread, args) != 0) {
		g_free(args->host);
		g_free(args->default_user);
		g_free(args);
		remmina_plugin_service->protocol_plugin_set_error(gp, "Failed to start authentication thread");
		return FALSE;
	}
	data->auth_thread_started = TRUE;
	return TRUE;
}

static gboolean applehp_plugin_close_connection(RemminaProtocolWidget *gp)
{
	AppleHPPluginData *data = GET_PLUGIN_DATA(gp);
	if (data == NULL) {
		return FALSE;
	}

	pthread_mutex_lock(&data->lock);
	data->closing = TRUE;
	uint64_t sess = data->session;
	data->session = 0;
	if (data->render_idle_id != 0) {
		g_source_remove(data->render_idle_id);
		data->render_idle_id = 0;
	}
	if (data->state_idle_id != 0) {
		g_source_remove(data->state_idle_id);
		data->state_idle_id = 0;
	}
	pthread_mutex_unlock(&data->lock);

	if (data->auth_thread_started) {
		pthread_join(data->auth_thread, NULL);
		data->auth_thread_started = FALSE;
	}

	if (sess != 0) {
		applehp_session_destroy(sess);
	}

	applehp_decoder_destroy(data->decoder);
	data->decoder = NULL;

	pthread_mutex_lock(&data->lock);
	free(data->rgba_buf);
	data->rgba_buf = NULL;
	data->rgba_cap = 0;
	pthread_mutex_unlock(&data->lock);

	if (!data->closed_signaled) {
		data->closed_signaled = TRUE;
		remmina_plugin_service->protocol_plugin_signal_connection_closed(gp);
	}
	return FALSE;
}

static gboolean applehp_plugin_query_feature(RemminaProtocolWidget *gp, const RemminaProtocolFeature *feature)
{
	(void)gp;
	(void)feature;
	return FALSE;
}

static void applehp_plugin_call_feature(RemminaProtocolWidget *gp, const RemminaProtocolFeature *feature)
{
	(void)gp;
	(void)feature;
}

static void applehp_plugin_send_keystrokes(RemminaProtocolWidget *gp, const guint keystrokes[], const gint keylen)
{
	AppleHPPluginData *data = GET_PLUGIN_DATA(gp);
	if (data == NULL) {
		return;
	}
	uint64_t sess = current_session(data);
	if (sess == 0) {
		return;
	}
	for (gint i = 0; i < keylen; i++) {
		applehp_send_key(sess, (int32_t)keystrokes[i], 1);
		applehp_send_key(sess, (int32_t)keystrokes[i], 0);
	}
}

static const RemminaProtocolSetting applehp_basic_settings[] = {
	{ REMMINA_PROTOCOL_SETTING_TYPE_SERVER,   "server",   NULL,            FALSE, "_rfb._tcp", NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_TEXT,     "username", "Username",      FALSE, NULL,        NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_PASSWORD, "password", "User password", FALSE, NULL,        NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_END,      NULL,       NULL,            FALSE, NULL,        NULL, NULL, NULL }
};

static const RemminaProtocolFeature applehp_features[] = {
	{ REMMINA_PROTOCOL_FEATURE_TYPE_END, 0, NULL, NULL, NULL, 0, 0, 0 }
};

static RemminaProtocolPlugin remmina_plugin_applehp = {
	REMMINA_PLUGIN_TYPE_PROTOCOL,
	APPLEHP_PLUGIN_NAME,
	APPLEHP_PLUGIN_DESCRIPTION,
	NULL,
	APPLEHP_PLUGIN_VERSION,
	"org.remmina.Remmina-vnc-symbolic",
	"org.remmina.Remmina-vnc-ssh-symbolic",
	applehp_basic_settings,
	NULL,
	REMMINA_PROTOCOL_SSH_SETTING_NONE,
	applehp_features,
	applehp_plugin_init,
	applehp_plugin_open_connection,
	applehp_plugin_close_connection,
	applehp_plugin_query_feature,
	applehp_plugin_call_feature,
	applehp_plugin_send_keystrokes,
	NULL,
	NULL,
	NULL
};

G_MODULE_EXPORT gboolean remmina_plugin_entry(RemminaPluginService *service);

gboolean remmina_plugin_entry(RemminaPluginService *service)
{
	remmina_plugin_service = service;
	return service->register_plugin((RemminaPlugin *)&remmina_plugin_applehp);
}
