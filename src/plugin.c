/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _POSIX_C_SOURCE 200809L

#include "bridge_types.h"
#include "libapplehp_bridge.h"
#include "decoder.h"
#include "keymap.h"

#include <drm_fourcc.h>
#include <epoxy/egl.h>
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
#define APPLEHP_DEFAULT_PORT        5900
#define APPLEHP_MAX_PRESSED_KEYS    32
#define APPLEHP_RESIZE_DEBOUNCE_MS  300
#define APPLEHP_VD_MIN_LONG_SIDE    800.0
#define APPLEHP_VD_MIN_SHORT_SIDE   525.0
#define APPLEHP_VD_MAX_SIDE         16384

static RemminaPluginService *remmina_plugin_service = NULL;

typedef enum {
	APPLEHP_GL_FMT_RGBA    = 0,
	APPLEHP_GL_FMT_VUYX    = 1,
	APPLEHP_GL_FMT_NV12    = 2,
	APPLEHP_GL_FMT_YUV444P = 3,
} AppleHPGLFormat;

typedef struct VirtualDisplaySpec {
	int32_t width;
	int32_t height;
	int32_t density;
	int32_t max_side;
} VirtualDisplaySpec;

typedef struct PendingHWFrame {
	void *hw_frame;
	int num_layers;
	AppleHPDRMLayer layers[APPLEHP_MAX_DRM_LAYERS];
	int32_t width;
	int32_t height;
	AppleHPColorSpace colorspace;
	int full_range;
} PendingHWFrame;

typedef struct PressedKey {
	int32_t mac_code;
	uint32_t keysym;
} PressedKey;

typedef struct AppleHPPluginData {
	RemminaProtocolWidget *gp;
	GtkWidget *event_box;
	GtkWidget *gl_area;

	/* OpenGL / EGL state (GTK main thread only) */
	GLuint program;
	GLuint vao;
	GLuint textures[APPLEHP_MAX_DRM_LAYERS];
	EGLImageKHR egl_images[APPLEHP_MAX_DRM_LAYERS];
	void *displayed_hw_frame;
	GLint loc_format;
	GLint loc_tex[APPLEHP_MAX_DRM_LAYERS];
	GLint loc_yuv_mat;
	GLint loc_yuv_offset;
	AppleHPGLFormat gl_fmt;
	AppleHPColorSpace yuv_cs;
	int yuv_full_range;
	int32_t tex_w;
	int32_t tex_h;
	gboolean gl_ready;
	gboolean egl_has_modifiers;
	gboolean egl_import_warned;

	/* Virtual display resize tracking (GTK main thread only except cur_vd/last_sent_vd under lock) */
	guint resize_timer_id;
	gboolean connected;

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
	gboolean egl_dmabuf_checked;
	gboolean egl_dmabuf_supported;
	VirtualDisplaySpec cur_vd;
	VirtualDisplaySpec last_sent_vd;

	gboolean pending_is_hw;
	PendingHWFrame pending_hw;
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
	"uniform int u_format;\n"
	"uniform sampler2D u_tex0;\n"
	"uniform sampler2D u_tex1;\n"
	"uniform sampler2D u_tex2;\n"
	"uniform mat3 u_yuv_mat;\n"
	"uniform vec3 u_yuv_offset;\n"
	"void main() {\n"
	"    if (u_format == 0) {\n"
	"        frag_color = vec4(texture(u_tex0, v_uv).rgb, 1.0);\n"
	"    } else {\n"
	"        vec3 yuv;\n"
	"        if (u_format == 1) {\n"
	"            vec4 s = texture(u_tex0, v_uv);\n"
	"            yuv = vec3(s.b, s.g, s.r);\n"
	"        } else if (u_format == 2) {\n"
	"            float y = texture(u_tex0, v_uv).r;\n"
	"            vec2 uv = texture(u_tex1, v_uv).rg;\n"
	"            yuv = vec3(y, uv.x, uv.y);\n"
	"        } else {\n"
	"            float y = texture(u_tex0, v_uv).r;\n"
	"            float u = texture(u_tex1, v_uv).r;\n"
	"            float v = texture(u_tex2, v_uv).r;\n"
	"            yuv = vec3(y, u, v);\n"
	"        }\n"
	"        vec3 rgb = clamp(u_yuv_mat * (yuv + u_yuv_offset), 0.0, 1.0);\n"
	"        frag_color = vec4(rgb, 1.0);\n"
	"    }\n"
	"}\n";

static void compute_yuv_matrix(AppleHPColorSpace cs, int full_range, float mat[9], float offset[3])
{
	float kr, kb;
	switch (cs) {
	case APPLEHP_CS_BT601:
		kr = 0.2990f;
		kb = 0.1140f;
		break;
	case APPLEHP_CS_BT2020:
		kr = 0.2627f;
		kb = 0.0593f;
		break;
	case APPLEHP_CS_BT709:
	default:
		kr = 0.2126f;
		kb = 0.0722f;
		break;
	}
	float kg = 1.0f - kr - kb;

	float y_scale = full_range ? 1.0f : (255.0f / 219.0f);
	float uv_scale = full_range ? 1.0f : (255.0f / 224.0f);
	offset[0] = full_range ? 0.0f : (-16.0f / 255.0f);
	offset[1] = -128.0f / 255.0f;
	offset[2] = -128.0f / 255.0f;

	float c_rv = 2.0f * (1.0f - kr);
	float c_gu = -2.0f * kb * (1.0f - kb) / kg;
	float c_gv = -2.0f * kr * (1.0f - kr) / kg;
	float c_bu = 2.0f * (1.0f - kb);

	/* Column-major 3x3 matrix for GLSL mat3 */
	mat[0] = y_scale;         mat[1] = y_scale;          mat[2] = y_scale;
	mat[3] = 0.0f;            mat[4] = c_gu * uv_scale;  mat[5] = c_bu * uv_scale;
	mat[6] = c_rv * uv_scale; mat[7] = c_gv * uv_scale;  mat[8] = 0.0f;
}

static void destroy_egl_images(AppleHPPluginData *data, EGLDisplay dpy)
{
	for (int i = 0; i < APPLEHP_MAX_DRM_LAYERS; i++) {
		if (data->egl_images[i] != EGL_NO_IMAGE_KHR) {
			if (dpy != EGL_NO_DISPLAY) {
				eglDestroyImageKHR(dpy, data->egl_images[i]);
			}
			data->egl_images[i] = EGL_NO_IMAGE_KHR;
		}
	}
}

static gboolean vd_spec_equal(const VirtualDisplaySpec *a, const VirtualDisplaySpec *b)
{
	return a->width == b->width &&
	       a->height == b->height &&
	       a->density == b->density;
}

static int32_t compute_max_monitor_side(GtkWidget *widget)
{
	int32_t max_side = 0;
	GdkDisplay *display = gtk_widget_get_display(widget);
	if (display == NULL) {
		return 0;
	}
	int n = gdk_display_get_n_monitors(display);
	for (int i = 0; i < n; i++) {
		GdkMonitor *mon = gdk_display_get_monitor(display, i);
		if (mon == NULL) {
			continue;
		}
		GdkRectangle geo;
		gdk_monitor_get_geometry(mon, &geo);
		int scale = gdk_monitor_get_scale_factor(mon);
		if (scale < 1) {
			scale = 1;
		}
		int32_t pw = geo.width * scale;
		int32_t ph = geo.height * scale;
		if (pw > max_side) max_side = pw;
		if (ph > max_side) max_side = ph;
	}
	return max_side;
}

static gboolean compute_virtual_display_spec(
	int32_t px_w,
	int32_t px_h,
	int32_t scale,
	int32_t monitor_max_side,
	VirtualDisplaySpec *out
)
{
	if (px_w <= 1 || px_h <= 1) {
		return FALSE;
	}
	int32_t density = scale >= 2 ? 2 : 1;
	double pts_w = (double)px_w / (double)density;
	double pts_h = (double)px_h / (double)density;

	double long_side = fmax(pts_w, pts_h);
	double short_side = fmin(pts_w, pts_h);
	double grow = 1.0;
	if (long_side < APPLEHP_VD_MIN_LONG_SIDE) {
		grow = fmax(grow, APPLEHP_VD_MIN_LONG_SIDE / long_side);
	}
	if (short_side < APPLEHP_VD_MIN_SHORT_SIDE) {
		grow = fmax(grow, APPLEHP_VD_MIN_SHORT_SIDE / short_side);
	}

	int32_t w = (int32_t)floor(pts_w * grow + 0.001);
	int32_t h = (int32_t)floor(pts_h * grow + 0.001);
	if (density == 1) {
		if (w > 2) w &= ~1;
		if (h > 2) h &= ~1;
	}
	if (w <= 0 || h <= 0) {
		return FALSE;
	}

	int32_t pixel_w = w * density;
	int32_t pixel_h = h * density;
	int32_t max_side = monitor_max_side;
	if (pixel_w > max_side) max_side = pixel_w;
	if (pixel_h > max_side) max_side = pixel_h;
	if (max_side > APPLEHP_VD_MAX_SIDE) max_side = APPLEHP_VD_MAX_SIDE;

	out->width = w;
	out->height = h;
	out->density = density;
	out->max_side = max_side;
	return TRUE;
}

static gboolean on_resize_debounce(gpointer user_data)
{
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	data->resize_timer_id = 0;

	pthread_mutex_lock(&data->lock);
	gboolean closing = data->closing;
	uint64_t sess = data->session;
	VirtualDisplaySpec spec = data->cur_vd;
	gboolean changed = (spec.width > 0 && spec.height > 0 && !vd_spec_equal(&spec, &data->last_sent_vd));
	if (!closing && sess != 0 && data->connected && changed) {
		data->last_sent_vd = spec;
	}
	pthread_mutex_unlock(&data->lock);

	if (!closing && sess != 0 && data->connected && changed) {
		applehp_set_virtual_display(sess, spec.width, spec.height, (double)spec.density,
			spec.max_side, spec.max_side);
	}
	return G_SOURCE_REMOVE;
}

static void update_viewport_vd(AppleHPPluginData *data, GtkWidget *area, int32_t px_w, int32_t px_h)
{
	int scale = gtk_widget_get_scale_factor(area);
	if (scale < 1) {
		scale = 1;
	}
	int32_t monitor_max = compute_max_monitor_side(area);
	VirtualDisplaySpec spec;
	if (!compute_virtual_display_spec(px_w, px_h, scale, monitor_max, &spec)) {
		return;
	}

	pthread_mutex_lock(&data->lock);
	gboolean closing = data->closing;
	data->cur_vd = spec;
	gboolean differs = !vd_spec_equal(&spec, &data->last_sent_vd);
	pthread_mutex_unlock(&data->lock);

	if (!closing && data->connected && differs) {
		if (data->resize_timer_id != 0) {
			g_source_remove(data->resize_timer_id);
		}
		data->resize_timer_id = g_timeout_add(APPLEHP_RESIZE_DEBOUNCE_MS, on_resize_debounce, data);
	}
}

static void on_gl_resize(GtkGLArea *area, gint width, gint height, gpointer user_data)
{
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	update_viewport_vd(data, GTK_WIDGET(area), (int32_t)width, (int32_t)height);
}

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

	EGLDisplay egl_dpy = eglGetCurrentDisplay();
	gboolean dmabuf_ok = (egl_dpy != EGL_NO_DISPLAY) &&
	                     epoxy_has_egl_extension(egl_dpy, "EGL_KHR_image_base") &&
	                     epoxy_has_egl_extension(egl_dpy, "EGL_EXT_image_dma_buf_import") &&
	                     epoxy_has_gl_extension("GL_OES_EGL_image");
	data->egl_has_modifiers = dmabuf_ok &&
	                          epoxy_has_egl_extension(egl_dpy, "EGL_EXT_image_dma_buf_import_modifiers");

	pthread_mutex_lock(&data->lock);
	data->egl_dmabuf_checked = TRUE;
	data->egl_dmabuf_supported = dmabuf_ok;
	pthread_mutex_unlock(&data->lock);

	gboolean use_es = gtk_gl_area_get_use_es(area);
	const char *v_prefix = use_es ? "#version 300 es\n" : "#version 150 core\n";
	const char *f_prefix = use_es ? "#version 300 es\nprecision highp float;\n" : "#version 150 core\n";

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
	glGenTextures(APPLEHP_MAX_DRM_LAYERS, data->textures);
	for (int i = 0; i < APPLEHP_MAX_DRM_LAYERS; i++) {
		glBindTexture(GL_TEXTURE_2D, data->textures[i]);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		data->egl_images[i] = EGL_NO_IMAGE_KHR;
	}
	glBindTexture(GL_TEXTURE_2D, 0);

	data->program = prog;
	data->loc_format = glGetUniformLocation(prog, "u_format");
	data->loc_tex[0] = glGetUniformLocation(prog, "u_tex0");
	data->loc_tex[1] = glGetUniformLocation(prog, "u_tex1");
	data->loc_tex[2] = glGetUniformLocation(prog, "u_tex2");
	data->loc_yuv_mat = glGetUniformLocation(prog, "u_yuv_mat");
	data->loc_yuv_offset = glGetUniformLocation(prog, "u_yuv_offset");
	data->gl_fmt = APPLEHP_GL_FMT_RGBA;
	data->tex_w = 0;
	data->tex_h = 0;
	data->gl_ready = TRUE;

	int scale = gtk_widget_get_scale_factor(GTK_WIDGET(area));
	if (scale < 1) scale = 1;
	int aw = gtk_widget_get_allocated_width(GTK_WIDGET(area));
	int ah = gtk_widget_get_allocated_height(GTK_WIDGET(area));
	if (aw > 1 && ah > 1) {
		update_viewport_vd(data, GTK_WIDGET(area), aw * scale, ah * scale);
	}
}

static void on_gl_unrealize(GtkGLArea *area, gpointer user_data)
{
	AppleHPPluginData *data = (AppleHPPluginData *)user_data;
	gtk_gl_area_make_current(area);
	if (gtk_gl_area_get_error(area) != NULL) {
		applehp_hwframe_unref(data->displayed_hw_frame);
		data->displayed_hw_frame = NULL;
		data->gl_ready = FALSE;
		return;
	}

	destroy_egl_images(data, eglGetCurrentDisplay());
	applehp_hwframe_unref(data->displayed_hw_frame);
	data->displayed_hw_frame = NULL;

	for (int i = 0; i < APPLEHP_MAX_DRM_LAYERS; i++) {
		if (data->textures[i] != 0) {
			glDeleteTextures(1, &data->textures[i]);
			data->textures[i] = 0;
		}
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

static gboolean import_hw_frame_to_gl(AppleHPPluginData *data, const PendingHWFrame *hw)
{
	static const EGLint plane_fd_attr[APPLEHP_MAX_DRM_PLANES] = {
		EGL_DMA_BUF_PLANE0_FD_EXT,
		EGL_DMA_BUF_PLANE1_FD_EXT,
		EGL_DMA_BUF_PLANE2_FD_EXT,
		EGL_DMA_BUF_PLANE3_FD_EXT,
	};
	static const EGLint plane_off_attr[APPLEHP_MAX_DRM_PLANES] = {
		EGL_DMA_BUF_PLANE0_OFFSET_EXT,
		EGL_DMA_BUF_PLANE1_OFFSET_EXT,
		EGL_DMA_BUF_PLANE2_OFFSET_EXT,
		EGL_DMA_BUF_PLANE3_OFFSET_EXT,
	};
	static const EGLint plane_pitch_attr[APPLEHP_MAX_DRM_PLANES] = {
		EGL_DMA_BUF_PLANE0_PITCH_EXT,
		EGL_DMA_BUF_PLANE1_PITCH_EXT,
		EGL_DMA_BUF_PLANE2_PITCH_EXT,
		EGL_DMA_BUF_PLANE3_PITCH_EXT,
	};
	static const EGLint plane_mod_lo_attr[APPLEHP_MAX_DRM_PLANES] = {
		EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
		EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
		EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
		EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
	};
	static const EGLint plane_mod_hi_attr[APPLEHP_MAX_DRM_PLANES] = {
		EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
		EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
		EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT,
		EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT,
	};

	EGLDisplay dpy = eglGetCurrentDisplay();
	if (dpy == EGL_NO_DISPLAY || hw->num_layers <= 0 || hw->num_layers > APPLEHP_MAX_DRM_LAYERS) {
		return FALSE;
	}

	AppleHPGLFormat gl_fmt;
	if (hw->num_layers == 1 &&
	    (hw->layers[0].format == DRM_FORMAT_XYUV8888 || hw->layers[0].format == DRM_FORMAT_AYUV)) {
		gl_fmt = APPLEHP_GL_FMT_VUYX;
	} else if (hw->num_layers == 2 &&
	           hw->layers[0].format == DRM_FORMAT_R8 &&
	           hw->layers[1].format == DRM_FORMAT_GR88) {
		gl_fmt = APPLEHP_GL_FMT_NV12;
	} else if (hw->num_layers == 3 &&
	           hw->layers[0].format == DRM_FORMAT_R8 &&
	           hw->layers[1].format == DRM_FORMAT_R8 &&
	           hw->layers[2].format == DRM_FORMAT_R8) {
		gl_fmt = APPLEHP_GL_FMT_YUV444P;
	} else {
		return FALSE;
	}

	EGLImageKHR new_imgs[APPLEHP_MAX_DRM_LAYERS] = {
		EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR
	};

	for (int l = 0; l < hw->num_layers; l++) {
		const AppleHPDRMLayer *layer = &hw->layers[l];
		uint32_t import_fourcc = layer->format;
		if (gl_fmt == APPLEHP_GL_FMT_VUYX) {
			/* Reinterpret packed XYUV8888/AYUV as raw 4-channel ABGR8888
			 * so the fragment shader samples raw (V, U, Y, X) directly. */
			import_fourcc = DRM_FORMAT_ABGR8888;
		}

		EGLint attrs[6 + APPLEHP_MAX_DRM_PLANES * 10 + 1];
		int n = 0;
		attrs[n++] = EGL_WIDTH;
		attrs[n++] = (EGLint)layer->width;
		attrs[n++] = EGL_HEIGHT;
		attrs[n++] = (EGLint)layer->height;
		attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
		attrs[n++] = (EGLint)import_fourcc;

		for (int p = 0; p < layer->num_planes && p < APPLEHP_MAX_DRM_PLANES; p++) {
			attrs[n++] = plane_fd_attr[p];
			attrs[n++] = (EGLint)layer->planes[p].fd;
			attrs[n++] = plane_off_attr[p];
			attrs[n++] = (EGLint)layer->planes[p].offset;
			attrs[n++] = plane_pitch_attr[p];
			attrs[n++] = (EGLint)layer->planes[p].pitch;
			if (data->egl_has_modifiers && layer->planes[p].modifier != DRM_FORMAT_MOD_INVALID) {
				attrs[n++] = plane_mod_lo_attr[p];
				attrs[n++] = (EGLint)(layer->planes[p].modifier & 0xffffffffu);
				attrs[n++] = plane_mod_hi_attr[p];
				attrs[n++] = (EGLint)(layer->planes[p].modifier >> 32);
			}
		}
		attrs[n++] = EGL_NONE;

		new_imgs[l] = eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
		if (new_imgs[l] == EGL_NO_IMAGE_KHR) {
			if (!data->egl_import_warned) {
				data->egl_import_warned = TRUE;
				remmina_plugin_service->_remmina_warning(
					__func__,
					"APPLEHP eglCreateImageKHR failed for layer %d (fourcc=0x%08x, err=0x%x)",
					l, import_fourcc, (unsigned int)eglGetError()
				);
			}
			for (int k = 0; k < l; k++) {
				eglDestroyImageKHR(dpy, new_imgs[k]);
			}
			return FALSE;
		}
	}

	for (int l = 0; l < hw->num_layers; l++) {
		glBindTexture(GL_TEXTURE_2D, data->textures[l]);
		glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, new_imgs[l]);
	}
	glBindTexture(GL_TEXTURE_2D, 0);

	destroy_egl_images(data, dpy);
	for (int l = 0; l < hw->num_layers; l++) {
		data->egl_images[l] = new_imgs[l];
	}

	applehp_hwframe_unref(data->displayed_hw_frame);
	data->displayed_hw_frame = hw->hw_frame;
	data->tex_w = hw->width;
	data->tex_h = hw->height;
	data->gl_fmt = gl_fmt;
	data->yuv_cs = hw->colorspace;
	data->yuv_full_range = hw->full_range;
	return TRUE;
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

	gboolean have_pending_hw = FALSE;
	PendingHWFrame pending_hw;
	memset(&pending_hw, 0, sizeof(pending_hw));
	void *old_displayed_hw = NULL;

	pthread_mutex_lock(&data->lock);
	if (data->frame_dirty) {
		if (data->pending_is_hw && data->pending_hw.hw_frame != NULL) {
			pending_hw = data->pending_hw;
			memset(&data->pending_hw, 0, sizeof(data->pending_hw));
			have_pending_hw = TRUE;
			data->frame_dirty = FALSE;
		} else if (!data->pending_is_hw && data->rgba_buf != NULL &&
		           data->frame_w > 0 && data->frame_h > 0) {
			if (data->displayed_hw_frame != NULL) {
				destroy_egl_images(data, eglGetCurrentDisplay());
				old_displayed_hw = data->displayed_hw_frame;
				data->displayed_hw_frame = NULL;
				data->tex_w = 0;
				data->tex_h = 0;
			}
			glBindTexture(GL_TEXTURE_2D, data->textures[0]);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			if (data->gl_fmt != APPLEHP_GL_FMT_RGBA ||
			    data->tex_w != data->frame_w || data->tex_h != data->frame_h) {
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
			data->gl_fmt = APPLEHP_GL_FMT_RGBA;
			data->frame_dirty = FALSE;
		}
	}
	pthread_mutex_unlock(&data->lock);

	applehp_hwframe_unref(old_displayed_hw);

	if (have_pending_hw) {
		if (!import_hw_frame_to_gl(data, &pending_hw)) {
			applehp_hwframe_unref(pending_hw.hw_frame);
		}
	}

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
	glUniform1i(data->loc_format, (GLint)data->gl_fmt);

	int bind_count = 1;
	if (data->gl_fmt == APPLEHP_GL_FMT_NV12) {
		bind_count = 2;
	} else if (data->gl_fmt == APPLEHP_GL_FMT_YUV444P) {
		bind_count = 3;
	}
	if (data->gl_fmt != APPLEHP_GL_FMT_RGBA) {
		float mat[9];
		float offset[3];
		compute_yuv_matrix(data->yuv_cs, data->yuv_full_range, mat, offset);
		glUniformMatrix3fv(data->loc_yuv_mat, 1, GL_FALSE, mat);
		glUniform3fv(data->loc_yuv_offset, 1, offset);
	}
	for (int i = 0; i < bind_count; i++) {
		glActiveTexture((GLenum)(GL_TEXTURE0 + i));
		glBindTexture(GL_TEXTURE_2D, data->textures[i]);
		glUniform1i(data->loc_tex[i], i);
	}

	glBindVertexArray(data->vao);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glBindVertexArray(0);
	for (int i = bind_count - 1; i >= 0; i--) {
		glActiveTexture((GLenum)(GL_TEXTURE0 + i));
		glBindTexture(GL_TEXTURE_2D, 0);
	}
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
		data->connected = TRUE;
		remmina_plugin_service->protocol_plugin_signal_connection_opened(data->gp);
		if (data->event_box != NULL) {
			gtk_widget_grab_focus(data->event_box);
		}
		if (data->gl_area != NULL) {
			int scale = gtk_widget_get_scale_factor(data->gl_area);
			if (scale < 1) scale = 1;
			int aw = gtk_widget_get_allocated_width(data->gl_area);
			int ah = gtk_widget_get_allocated_height(data->gl_area);
			if (aw > 1 && ah > 1) {
				update_viewport_vd(data, data->gl_area, aw * scale, ah * scale);
			}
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

	AppleHPPluginData *data = (AppleHPPluginData *)userdata;
	pthread_mutex_lock(&data->lock);
	int allow_vaapi = (!data->egl_dmabuf_checked || data->egl_dmabuf_supported) ? 1 : 0;
	pthread_mutex_unlock(&data->lock);

	applehp_decoder_destroy(data->decoder);
	data->decoder = applehp_decoder_create(
		codec, chroma_format, hdr,
		param_sets, param_sets_size,
		1, allow_vaapi
	);
	data->waiting_for_sync = 1;
	data->consecutive_errors = 0;

	if (data->decoder == NULL) {
		pthread_mutex_lock(&data->lock);
		if (!data->closing) {
			data->pending_error = TRUE;
			snprintf(data->pending_error_msg, sizeof(data->pending_error_msg),
				"Failed to initialize video decoder");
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
	if (res == APPLEHP_DECODE_OK && frame.width > 0 && frame.height > 0) {
		data->consecutive_errors = 0;
		void *old_hw = NULL;

		if (frame.is_hw && frame.hw_frame != NULL) {
			pthread_mutex_lock(&data->lock);
			if (!data->closing) {
				old_hw = data->pending_hw.hw_frame;
				data->pending_hw.hw_frame = frame.hw_frame;
				data->pending_hw.num_layers = frame.num_layers;
				memcpy(data->pending_hw.layers, frame.layers, sizeof(data->pending_hw.layers));
				data->pending_hw.width = frame.width;
				data->pending_hw.height = frame.height;
				data->pending_hw.colorspace = frame.colorspace;
				data->pending_hw.full_range = frame.full_range;
				data->pending_is_hw = TRUE;
				data->frame_w = frame.width;
				data->frame_h = frame.height;
				data->frame_dirty = TRUE;
				if (data->render_idle_id == 0) {
					data->render_idle_id = g_idle_add(on_frame_idle, data);
				}
			} else {
				old_hw = frame.hw_frame;
			}
			pthread_mutex_unlock(&data->lock);
			applehp_hwframe_unref(old_hw);
		} else if (!frame.is_hw && frame.rgba != NULL) {
			size_t bytes = (size_t)frame.rgba_stride * (size_t)frame.height;

			pthread_mutex_lock(&data->lock);
			if (!data->closing) {
				old_hw = data->pending_hw.hw_frame;
				memset(&data->pending_hw, 0, sizeof(data->pending_hw));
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
					data->pending_is_hw = FALSE;
					data->frame_w = frame.width;
					data->frame_h = frame.height;
					data->frame_dirty = TRUE;
					if (data->render_idle_id == 0) {
						data->render_idle_id = g_idle_add(on_frame_idle, data);
					}
				}
			}
			pthread_mutex_unlock(&data->lock);
			applehp_hwframe_unref(old_hw);
		} else {
			applehp_hwframe_unref(frame.hw_frame);
		}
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
	if (on_main_thread && data->gl_area != NULL) {
		int scale = gtk_widget_get_scale_factor(data->gl_area);
		if (scale < 1) scale = 1;
		int aw = gtk_widget_get_allocated_width(data->gl_area);
		int ah = gtk_widget_get_allocated_height(data->gl_area);
		if (aw > 1 && ah > 1) {
			update_viewport_vd(data, data->gl_area, aw * scale, ah * scale);
		}
	}

	pthread_mutex_lock(&data->lock);
	VirtualDisplaySpec init_vd = data->cur_vd;
	pthread_mutex_unlock(&data->lock);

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
		init_vd.width, init_vd.height, (double)init_vd.density,
		init_vd.max_side, init_vd.max_side,
		(applehp_vaapi_hevc_profiles(NULL) & APPLEHP_VAAPI_HEVC_MAIN444) != 0,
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
	if (init_vd.width > 0 && init_vd.height > 0) {
		data->last_sent_vd = init_vd;
	}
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
	applehp_hwframe_unref(data->pending_hw.hw_frame);
	data->pending_hw.hw_frame = NULL;
	applehp_hwframe_unref(data->displayed_hw_frame);
	data->displayed_hw_frame = NULL;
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
	g_signal_connect(data->gl_area, "resize", G_CALLBACK(on_gl_resize), data);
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

	if (data->resize_timer_id != 0) {
		g_source_remove(data->resize_timer_id);
		data->resize_timer_id = 0;
	}
	data->connected = FALSE;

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

	if (data->gl_area != NULL && gtk_widget_get_realized(data->gl_area)) {
		gtk_gl_area_make_current(GTK_GL_AREA(data->gl_area));
		if (gtk_gl_area_get_error(GTK_GL_AREA(data->gl_area)) == NULL) {
			destroy_egl_images(data, eglGetCurrentDisplay());
		}
	}
	applehp_hwframe_unref(data->displayed_hw_frame);
	data->displayed_hw_frame = NULL;

	pthread_mutex_lock(&data->lock);
	void *pending_hw = data->pending_hw.hw_frame;
	memset(&data->pending_hw, 0, sizeof(data->pending_hw));
	free(data->rgba_buf);
	data->rgba_buf = NULL;
	data->rgba_cap = 0;
	pthread_mutex_unlock(&data->lock);
	applehp_hwframe_unref(pending_hw);

	applehp_decoder_destroy(data->decoder);
	data->decoder = NULL;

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
