// SPDX-License-Identifier: GPL-2.0-only
/*
 * Interactive OpenGL ES 2.0 Wayland demo for ST-Ericsson U8500 Mali-400 (Lima).
 *
 * Renders a two-pass GLES2 scene directly onto a Wayland xdg_toplevel surface:
 *   1. 3D Phong + Fresnel rim-lit rotating trefoil torus knot (3,840 tris)
 *      with depth buffering and touch-drag rotation (drawn first for early-Z).
 *   2. Procedural plasma + grid backdrop with touch-reactive ripple rings.
 *
 * Build (against Debian armhf Wayland/EGL/GLES2 headers + xdg-shell protocol):
 *   wayland-scanner client-header xdg-shell.xml xdg-shell-client-protocol.h
 *   wayland-scanner private-code  xdg-shell.xml xdg-shell-client-protocol.c
 *   arm-linux-gnueabihf-gcc -O2 -Wall -Wextra \
 *       lima-wayland-demo.c xdg-shell-client-protocol.c \
 *       -lwayland-client -lwayland-egl -lEGL -lGLESv2 -lm -o lima-wayland-demo
 */

#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include "xdg-shell-client-protocol.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MAX_RIPPLES 4
#define KNOT_SEGS   96
#define KNOT_RINGS  20

struct ripple {
	float x, y;
	float t0;
	float active;
};

struct app {
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct xdg_wm_base *wm_base;
	struct wl_seat *seat;
	struct wl_touch *touch;
	struct wl_pointer *pointer;
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *xdg_toplevel;
	struct wl_egl_window *egl_window;

	EGLDisplay egl_dpy;
	EGLContext egl_ctx;
	EGLSurface egl_surf;

	int width, height;
	bool configured;
	bool fullscreen;
	bool running;
	int swap_interval;
	double max_seconds;

	/* Touch / drag interaction */
	bool dragging;
	int32_t drag_id;
	float last_x, last_y;
	float rot_x, rot_y;
	float vel_x, vel_y;
	struct ripple ripples[MAX_RIPPLES];
	int next_ripple;
	double start_s;

	/* GL resources */
	GLuint bg_prog;
	GLuint knot_prog;
	GLuint bg_vbo;
	GLuint knot_vbo;
	GLuint knot_ibo;
	GLsizei knot_idx_count;

	/* BG uniforms */
	GLint bg_u_time;
	GLint bg_u_res;
	GLint bg_u_ripples;

	/* Knot uniforms */
	GLint kn_u_mvp;
	GLint kn_u_mv;
	GLint kn_u_time;
};

static volatile sig_atomic_t g_stop;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static double now_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void add_ripple(struct app *a, float sx, float sy)
{
	struct ripple *r = &a->ripples[a->next_ripple];

	a->next_ripple = (a->next_ripple + 1) % MAX_RIPPLES;
	r->x = sx / (float)(a->width > 0 ? a->width : 1);
	r->y = 1.0f - sy / (float)(a->height > 0 ? a->height : 1);
	r->t0 = (float)(now_sec() - a->start_s);
	r->active = 1.0f;
}

/* --- Wayland listeners --- */

static void xdg_wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
	.ping = xdg_wm_base_ping,
};

static void xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial)
{
	struct app *a = data;

	xdg_surface_ack_configure(xs, serial);
	a->configured = true;
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure,
};

static void xdg_toplevel_configure(void *data, struct xdg_toplevel *xt,
				   int32_t w, int32_t h, struct wl_array *states)
{
	struct app *a = data;

	(void)xt;
	(void)states;
	if (w > 0 && h > 0 && (w != a->width || h != a->height)) {
		a->width = w;
		a->height = h;
		if (a->egl_window)
			wl_egl_window_resize(a->egl_window, w, h, 0, 0);
	}
}

static void xdg_toplevel_close(void *data, struct xdg_toplevel *xt)
{
	struct app *a = data;

	(void)xt;
	a->running = false;
}

static const struct xdg_toplevel_listener xdg_toplevel_listener = {
	.configure = xdg_toplevel_configure,
	.close = xdg_toplevel_close,
};

static void touch_down(void *data, struct wl_touch *t, uint32_t serial,
		       uint32_t time, struct wl_surface *surf, int32_t id,
		       wl_fixed_t x, wl_fixed_t y)
{
	struct app *a = data;
	float fx = (float)wl_fixed_to_double(x);
	float fy = (float)wl_fixed_to_double(y);

	(void)t; (void)serial; (void)time; (void)surf;
	add_ripple(a, fx, fy);
	if (!a->dragging) {
		a->dragging = true;
		a->drag_id = id;
		a->last_x = fx;
		a->last_y = fy;
	}
}

static void touch_up(void *data, struct wl_touch *t, uint32_t serial,
		     uint32_t time, int32_t id)
{
	struct app *a = data;

	(void)t; (void)serial; (void)time;
	if (a->dragging && a->drag_id == id)
		a->dragging = false;
}

static void touch_motion(void *data, struct wl_touch *t, uint32_t time,
			 int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	struct app *a = data;
	float fx = (float)wl_fixed_to_double(x);
	float fy = (float)wl_fixed_to_double(y);

	(void)t; (void)time;
	if (a->dragging && a->drag_id == id) {
		float dx = fx - a->last_x;
		float dy = fy - a->last_y;
		a->rot_y += dx * 0.012f;
		a->rot_x += dy * 0.012f;
		a->vel_y = dx * 0.012f;
		a->vel_x = dy * 0.012f;
		a->last_x = fx;
		a->last_y = fy;
	}
}

static void touch_frame(void *data, struct wl_touch *t) { (void)data; (void)t; }
static void touch_cancel(void *data, struct wl_touch *t)
{
	struct app *a = data;
	(void)t;
	a->dragging = false;
}

static const struct wl_touch_listener touch_listener = {
	.down = touch_down,
	.up = touch_up,
	.motion = touch_motion,
	.frame = touch_frame,
	.cancel = touch_cancel,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
	struct app *a = data;

	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !a->touch) {
		a->touch = wl_seat_get_touch(seat);
		wl_touch_add_listener(a->touch, &touch_listener, a);
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
	(void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
			    const char *iface, uint32_t version)
{
	struct app *a = data;

	(void)version;
	if (strcmp(iface, wl_compositor_interface.name) == 0) {
		a->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
	} else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
		a->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(a->wm_base, &wm_base_listener, a);
	} else if (strcmp(iface, wl_seat_interface.name) == 0) {
		a->seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
		wl_seat_add_listener(a->seat, &seat_listener, a);
	}
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_remove,
};

/* --- Shaders & 3D math --- */

static const char *bg_vs =
	"precision mediump float;\n"
	"attribute vec2 a_pos;\n"
	"uniform vec2 u_res;\n"
	"varying vec2 v_uv;\n"
	"varying vec2 v_p;\n"
	"void main() {\n"
	"  v_uv = a_pos * 0.5 + 0.5;\n"
	"  v_p = (v_uv - 0.5) * vec2(u_res.x / u_res.y, 1.0);\n"
	"  gl_Position = vec4(a_pos, 0.999, 1.0);\n"
	"}\n";

static const char *bg_fs =
	"precision mediump float;\n"
	"varying vec2 v_uv;\n"
	"varying vec2 v_p;\n"
	"uniform float u_time;\n"
	"uniform vec2 u_res;\n"
	"uniform vec4 u_ripples[4];\n"
	"void main() {\n"
	"  float t = u_time * 0.9;\n"
	"  float w = sin(v_p.x * 5.0 + t) + sin(v_p.y * 5.5 - t * 1.1);\n"
	"  vec3 col = vec3(0.05, 0.08, 0.15)\n"
	"           + vec3(0.05 * w, 0.04 * sin(w + 2.0), -0.05 * w);\n"
	"  vec2 g = abs(fract(v_p * 7.0) - 0.5);\n"
	"  float gm = max(g.x, g.y);\n"
	"  float grid = clamp((gm - 0.47) * 33.0, 0.0, 1.0);\n"
	"  col += grid * vec3(0.05, 0.18, 0.28);\n"
	"  float aspect = u_res.x / u_res.y;\n"
	"  for (int i = 0; i < 4; i++) {\n"
	"    vec4 r = u_ripples[i];\n"
	"    if (r.w > 0.5) {\n"
	"      float age = u_time - r.z;\n"
	"      if (age >= 0.0 && age < 2.0) {\n"
	"        vec2 d = (v_uv - r.xy) * vec2(aspect, 1.0);\n"
	"        float ring = max(0.0, 1.0 - abs(length(d) - age * 0.65) * 26.0);\n"
	"        col += (ring * ring) * (1.0 - age * 0.5) * vec3(0.25, 0.9, 1.0);\n"
	"      }\n"
	"    }\n"
	"  }\n"
	"  gl_FragColor = vec4(col, 1.0);\n"
	"}\n";

static const char *knot_vs =
	"attribute vec3 a_pos;\n"
	"attribute vec3 a_nrm;\n"
	"uniform mat4 u_mvp;\n"
	"uniform mat4 u_mv;\n"
	"uniform float u_time;\n"
	"varying vec3 v_nrm;\n"
	"varying vec3 v_base;\n"
	"void main() {\n"
	"  v_nrm = normalize((u_mv * vec4(a_nrm, 0.0)).xyz);\n"
	"  float hue = atan(a_pos.y, a_pos.x) + u_time * 0.8;\n"
	"  v_base = 0.52 + 0.45 * vec3(sin(hue), sin(hue + 2.094), sin(hue + 4.188));\n"
	"  gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
	"}\n";

static const char *knot_fs =
	"precision mediump float;\n"
	"varying vec3 v_nrm;\n"
	"varying vec3 v_base;\n"
	"void main() {\n"
	"  vec3 N = normalize(v_nrm);\n"
	"  const vec3 L1 = vec3(0.45, 0.60, 0.66);\n"
	"  const vec3 H1 = vec3(0.25, 0.33, 0.91);\n"
	"  const vec3 L2 = vec3(-0.67, -0.48, 0.57);\n"
	"  float d1 = max(dot(N, L1), 0.0);\n"
	"  float d2 = max(dot(N, L2), 0.0);\n"
	"  float nh = max(dot(N, H1), 0.0);\n"
	"  float nh2 = nh * nh;\n"
	"  float nh4 = nh2 * nh2;\n"
	"  float s1 = nh4 * nh4 * nh4;\n"
	"  float f = 1.0 - max(N.z, 0.0);\n"
	"  float rim = f * f;\n"
	"  vec3 col = v_base * (0.20 + 0.78 * d1) + vec3(0.95, 0.35, 0.78) * (0.35 * d2)\n"
	"           + vec3(1.0, 0.98, 0.92) * (0.75 * s1) + vec3(0.25, 0.92, 1.0) * (0.60 * rim);\n"
	"  gl_FragColor = vec4(col, 1.0);\n"
	"}\n";

static GLuint compile_shader(GLenum type, const char *src)
{
	GLuint sh = glCreateShader(type);
	GLint ok = 0;

	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetShaderInfoLog(sh, sizeof(log), NULL, log);
		fprintf(stderr, "shader compile error: %s\n", log);
		return 0;
	}
	return sh;
}

static GLuint link_program(const char *vs_src, const char *fs_src,
			   const char *attr0, const char *attr1)
{
	GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
	GLuint pr = glCreateProgram();
	GLint ok = 0;

	glAttachShader(pr, vs);
	glAttachShader(pr, fs);
	glBindAttribLocation(pr, 0, attr0);
	if (attr1)
		glBindAttribLocation(pr, 1, attr1);
	glLinkProgram(pr);
	glGetProgramiv(pr, GL_LINK_STATUS, &ok);
	glDeleteShader(vs);
	glDeleteShader(fs);
	if (!ok) {
		char log[512];
		glGetProgramInfoLog(pr, sizeof(log), NULL, log);
		fprintf(stderr, "program link error: %s\n", log);
		return 0;
	}
	return pr;
}

static void mat4_mul(float out[16], const float a[16], const float b[16])
{
	float r[16];

	for (int c = 0; c < 4; c++) {
		for (int row = 0; row < 4; row++) {
			r[c * 4 + row] =
				a[0 * 4 + row] * b[c * 4 + 0] +
				a[1 * 4 + row] * b[c * 4 + 1] +
				a[2 * 4 + row] * b[c * 4 + 2] +
				a[3 * 4 + row] * b[c * 4 + 3];
		}
	}
	memcpy(out, r, sizeof(r));
}

static void mat4_perspective(float m[16], float fovy_rad, float aspect, float zn, float zf)
{
	float f = 1.0f / tanf(fovy_rad * 0.5f);

	memset(m, 0, 16 * sizeof(float));
	m[0] = f / aspect;
	m[5] = f;
	m[10] = (zf + zn) / (zn - zf);
	m[11] = -1.0f;
	m[14] = (2.0f * zf * zn) / (zn - zf);
}

static void mat4_rot_x(float m[16], float a)
{
	float c = cosf(a), s = sinf(a);

	memset(m, 0, 16 * sizeof(float));
	m[0] = 1.0f; m[15] = 1.0f;
	m[5] = c; m[6] = s; m[9] = -s; m[10] = c;
}

static void mat4_rot_y(float m[16], float a)
{
	float c = cosf(a), s = sinf(a);

	memset(m, 0, 16 * sizeof(float));
	m[5] = 1.0f; m[15] = 1.0f;
	m[0] = c; m[2] = -s; m[8] = s; m[10] = c;
}

static void mat4_translate(float m[16], float x, float y, float z)
{
	memset(m, 0, 16 * sizeof(float));
	m[0] = m[5] = m[10] = m[15] = 1.0f;
	m[12] = x; m[13] = y; m[14] = z;
}

static void knot_point(float u, float p[3])
{
	float c2 = cosf(2.0f * u), s2 = sinf(2.0f * u);
	float c3 = cosf(3.0f * u), s3 = sinf(3.0f * u);
	float r = 0.72f + 0.30f * c3;

	p[0] = r * c2;
	p[1] = r * s2;
	p[2] = 0.38f * s3;
}

static void v3_norm(float v[3])
{
	float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}

static void v3_cross(float out[3], const float a[3], const float b[3])
{
	out[0] = a[1] * b[2] - a[2] * b[1];
	out[1] = a[2] * b[0] - a[0] * b[2];
	out[2] = a[0] * b[1] - a[1] * b[0];
}

static void build_geometry(struct app *a)
{
	static const float quad[] = {
		-1.0f, -1.0f,  1.0f, -1.0f, -1.0f,  1.0f,
		-1.0f,  1.0f,  1.0f, -1.0f,  1.0f,  1.0f,
	};
	glGenBuffers(1, &a->bg_vbo);
	glBindBuffer(GL_ARRAY_BUFFER, a->bg_vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);

	const int nv = (KNOT_SEGS + 1) * (KNOT_RINGS + 1);
	const int ni = KNOT_SEGS * KNOT_RINGS * 6;
	float *verts = malloc((size_t)nv * 6 * sizeof(float));
	uint16_t *idx = malloc((size_t)ni * sizeof(uint16_t));
	const float tube_r = 0.19f;

	for (int i = 0; i <= KNOT_SEGS; i++) {
		float u = (float)i / (float)KNOT_SEGS * 2.0f * (float)M_PI;
		float p[3], p_next[3], T[3], up[3] = { 0.0f, 0.0f, 1.0f }, B[3], N[3];

		knot_point(u, p);
		knot_point(u + 0.002f, p_next);
		T[0] = p_next[0] - p[0];
		T[1] = p_next[1] - p[1];
		T[2] = p_next[2] - p[2];
		v3_norm(T);
		v3_cross(B, T, up);
		if (B[0] * B[0] + B[1] * B[1] + B[2] * B[2] < 1e-4f) {
			up[0] = 0.0f; up[1] = 1.0f; up[2] = 0.0f;
			v3_cross(B, T, up);
		}
		v3_norm(B);
		v3_cross(N, B, T);
		v3_norm(N);

		for (int j = 0; j <= KNOT_RINGS; j++) {
			float v = (float)j / (float)KNOT_RINGS * 2.0f * (float)M_PI;
			float cv = cosf(v), sv = sinf(v);
			float nrm[3] = {
				N[0] * cv + B[0] * sv,
				N[1] * cv + B[1] * sv,
				N[2] * cv + B[2] * sv,
			};
			v3_norm(nrm);
			int k = (i * (KNOT_RINGS + 1) + j) * 6;
			verts[k + 0] = p[0] + tube_r * nrm[0];
			verts[k + 1] = p[1] + tube_r * nrm[1];
			verts[k + 2] = p[2] + tube_r * nrm[2];
			verts[k + 3] = nrm[0];
			verts[k + 4] = nrm[1];
			verts[k + 5] = nrm[2];
		}
	}

	int o = 0;
	for (int i = 0; i < KNOT_SEGS; i++) {
		for (int j = 0; j < KNOT_RINGS; j++) {
			uint16_t a0 = (uint16_t)(i * (KNOT_RINGS + 1) + j);
			uint16_t a1 = (uint16_t)((i + 1) * (KNOT_RINGS + 1) + j);
			uint16_t b0 = (uint16_t)(a0 + 1);
			uint16_t b1 = (uint16_t)(a1 + 1);
			idx[o++] = a0; idx[o++] = a1; idx[o++] = b0;
			idx[o++] = b0; idx[o++] = a1; idx[o++] = b1;
		}
	}

	glGenBuffers(1, &a->knot_vbo);
	glBindBuffer(GL_ARRAY_BUFFER, a->knot_vbo);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * 6 * sizeof(float)), verts, GL_STATIC_DRAW);

	glGenBuffers(1, &a->knot_ibo);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, a->knot_ibo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(ni * sizeof(uint16_t)), idx, GL_STATIC_DRAW);
	a->knot_idx_count = ni;

	free(verts);
	free(idx);
}

static void render_frame(struct app *a, float t)
{
	glViewport(0, 0, a->width, a->height);
	glDepthMask(GL_TRUE);
	glClear(GL_DEPTH_BUFFER_BIT);

	/* Pass 1: 3D Phong + Fresnel trefoil torus knot (drawn first for early-Z) */
	if (!a->dragging) {
		a->rot_y += 0.018f + a->vel_y;
		a->rot_x += 0.011f + a->vel_x;
		a->vel_x *= 0.94f;
		a->vel_y *= 0.94f;
	}

	float proj[16], trans[16], rx[16], ry[16], rot[16], mv[16], mvp[16];
	float aspect = (float)a->width / (float)(a->height > 0 ? a->height : 1);
	float cam_z = aspect < 0.75f ? -4.8f : -3.6f;
	mat4_perspective(proj, 45.0f * (float)M_PI / 180.0f, aspect, 0.2f, 20.0f);
	mat4_translate(trans, 0.0f, 0.0f, cam_z);
	mat4_rot_x(rx, a->rot_x);
	mat4_rot_y(ry, a->rot_y);
	mat4_mul(rot, ry, rx);
	mat4_mul(mv, trans, rot);
	mat4_mul(mvp, proj, mv);

	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glEnable(GL_CULL_FACE);
	glUseProgram(a->knot_prog);
	glUniformMatrix4fv(a->kn_u_mvp, 1, GL_FALSE, mvp);
	glUniformMatrix4fv(a->kn_u_mv, 1, GL_FALSE, mv);
	glUniform1f(a->kn_u_time, t);

	glBindBuffer(GL_ARRAY_BUFFER, a->knot_vbo);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, a->knot_ibo);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)0);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)(3 * sizeof(float)));
	glDrawElements(GL_TRIANGLES, a->knot_idx_count, GL_UNSIGNED_SHORT, (void *)0);
	glDisable(GL_CULL_FACE);

	/* Pass 2: procedural plasma + grid + touch ripples (early-Z culled behind knot) */
	glDepthMask(GL_FALSE);
	glDepthFunc(GL_LEQUAL);
	glUseProgram(a->bg_prog);
	glUniform1f(a->bg_u_time, t);
	glUniform2f(a->bg_u_res, (float)a->width, (float)a->height);
	float rdata[MAX_RIPPLES * 4];
	for (int i = 0; i < MAX_RIPPLES; i++) {
		rdata[i * 4 + 0] = a->ripples[i].x;
		rdata[i * 4 + 1] = a->ripples[i].y;
		rdata[i * 4 + 2] = a->ripples[i].t0;
		rdata[i * 4 + 3] = a->ripples[i].active;
	}
	glUniform4fv(a->bg_u_ripples, MAX_RIPPLES, rdata);
	glBindBuffer(GL_ARRAY_BUFFER, a->bg_vbo);
	glEnableVertexAttribArray(0);
	glDisableVertexAttribArray(1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (void *)0);
	glDrawArrays(GL_TRIANGLES, 0, 6);
	glDepthMask(GL_TRUE);

	eglSwapBuffers(a->egl_dpy, a->egl_surf);
}

int main(int argc, char **argv)
{
	struct app a = {
		.width = 440,
		.height = 700,
		.running = true,
		.swap_interval = 1,
		.max_seconds = 0.0,
	};

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--fullscreen"))
			a.fullscreen = true;
		else if (!strcmp(argv[i], "--swap-interval") && i + 1 < argc)
			a.swap_interval = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
			a.max_seconds = atof(argv[++i]);
		else if (!strcmp(argv[i], "--size") && i + 2 < argc) {
			a.width = atoi(argv[++i]);
			a.height = atoi(argv[++i]);
		}
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	a.display = wl_display_connect(NULL);
	if (!a.display) {
		fprintf(stderr, "Failed to connect to Wayland display\n");
		return 1;
	}
	a.registry = wl_display_get_registry(a.display);
	wl_registry_add_listener(a.registry, &registry_listener, &a);
	wl_display_roundtrip(a.display);

	if (!a.compositor || !a.wm_base) {
		fprintf(stderr, "Missing wl_compositor or xdg_wm_base\n");
		return 1;
	}

	a.surface = wl_compositor_create_surface(a.compositor);
	a.xdg_surface = xdg_wm_base_get_xdg_surface(a.wm_base, a.surface);
	xdg_surface_add_listener(a.xdg_surface, &xdg_surface_listener, &a);
	a.xdg_toplevel = xdg_surface_get_toplevel(a.xdg_surface);
	xdg_toplevel_add_listener(a.xdg_toplevel, &xdg_toplevel_listener, &a);
	xdg_toplevel_set_title(a.xdg_toplevel, "Lima Mali-400 Wayland GLES2");
	xdg_toplevel_set_app_id(a.xdg_toplevel, "org.gkiw.lima-demo");
	if (a.fullscreen)
		xdg_toplevel_set_fullscreen(a.xdg_toplevel, NULL);
	wl_surface_commit(a.surface);
	while (!a.configured)
		wl_display_dispatch(a.display);

	/* EGL / GLES2 init */
	a.egl_dpy = eglGetDisplay((EGLNativeDisplayType)a.display);
	EGLint maj = 0, min = 0;
	if (!eglInitialize(a.egl_dpy, &maj, &min)) {
		fprintf(stderr, "eglInitialize failed (0x%x)\n", eglGetError());
		return 1;
	}

	static const EGLint cfg_attr[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8,
		EGL_DEPTH_SIZE, 16,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_NONE
	};
	EGLConfig cfg;
	EGLint ncfg = 0;
	if (!eglChooseConfig(a.egl_dpy, cfg_attr, &cfg, 1, &ncfg) || ncfg < 1) {
		fprintf(stderr, "eglChooseConfig failed\n");
		return 1;
	}
	eglBindAPI(EGL_OPENGL_ES_API);
	static const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	a.egl_ctx = eglCreateContext(a.egl_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
	a.egl_window = wl_egl_window_create(a.surface, a.width, a.height);
	a.egl_surf = eglCreateWindowSurface(a.egl_dpy, cfg, (EGLNativeWindowType)a.egl_window, NULL);
	if (!eglMakeCurrent(a.egl_dpy, a.egl_surf, a.egl_surf, a.egl_ctx)) {
		fprintf(stderr, "eglMakeCurrent failed (0x%x)\n", eglGetError());
		return 1;
	}
	eglSwapInterval(a.egl_dpy, a.swap_interval);

	printf("EGL %d.%d | GL_VENDOR=%s | GL_RENDERER=%s | GL_VERSION=%s\n",
	       maj, min,
	       glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
	printf("Surface: %dx%d (fullscreen=%d, swap_interval=%d, knot=%d tris)\n",
	       a.width, a.height, a.fullscreen, a.swap_interval, KNOT_SEGS * KNOT_RINGS * 2);
	fflush(stdout);

	a.bg_prog = link_program(bg_vs, bg_fs, "a_pos", NULL);
	a.knot_prog = link_program(knot_vs, knot_fs, "a_pos", "a_nrm");
	if (!a.bg_prog || !a.knot_prog)
		return 1;

	a.bg_u_time = glGetUniformLocation(a.bg_prog, "u_time");
	a.bg_u_res = glGetUniformLocation(a.bg_prog, "u_res");
	a.bg_u_ripples = glGetUniformLocation(a.bg_prog, "u_ripples");
	a.kn_u_mvp = glGetUniformLocation(a.knot_prog, "u_mvp");
	a.kn_u_mv = glGetUniformLocation(a.knot_prog, "u_mv");
	a.kn_u_time = glGetUniformLocation(a.knot_prog, "u_time");

	build_geometry(&a);

	/* Seed an initial center ripple so the first frame already shows rings */
	a.start_s = now_sec();
	add_ripple(&a, (float)a.width * 0.5f, (float)a.height * 0.5f);

	double last_fps_s = a.start_s;
	int fps_frames = 0;
	int total_frames = 0;

	while (a.running && !g_stop) {
		while (wl_display_prepare_read(a.display) != 0)
			wl_display_dispatch_pending(a.display);
		wl_display_flush(a.display);
		wl_display_cancel_read(a.display);
		wl_display_dispatch_pending(a.display);

		double now = now_sec();
		float elapsed = (float)(now - a.start_s);
		render_frame(&a, elapsed);
		fps_frames++;
		total_frames++;

		if (now - last_fps_s >= 1.0) {
			printf("lima-wayland-demo: %.1f fps (%dx%d, frames=%d)\n",
			       (double)fps_frames / (now - last_fps_s),
			       a.width, a.height, total_frames);
			fflush(stdout);
			fps_frames = 0;
			last_fps_s = now;
		}
		if (a.max_seconds > 0.0 && elapsed >= a.max_seconds)
			break;
	}

	double dt = now_sec() - a.start_s;
	printf("lima-wayland-demo: done %d frames in %.2f s (avg %.1f fps)\n",
	       total_frames, dt, dt > 0.0 ? (double)total_frames / dt : 0.0);

	eglMakeCurrent(a.egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(a.egl_dpy, a.egl_surf);
	eglDestroyContext(a.egl_dpy, a.egl_ctx);
	eglTerminate(a.egl_dpy);
	wl_egl_window_destroy(a.egl_window);
	xdg_toplevel_destroy(a.xdg_toplevel);
	xdg_surface_destroy(a.xdg_surface);
	wl_surface_destroy(a.surface);
	wl_display_disconnect(a.display);
	return 0;
}
