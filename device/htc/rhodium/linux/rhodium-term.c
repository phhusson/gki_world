// SPDX-License-Identifier: GPL-2.0-only
/*
 * rhodium-term: Hardware-accelerated DRM/KMS landscape agent terminal
 * for HTC Touch Pro2 (Rhodium / Qualcomm MSM7200A / MDP 3.0.7).
 *
 * Features:
 *   - Direct /dev/dri/card0 Atomic KMS RGB565 zero-copy DMA2 scanout with
 *     FB_DAMAGE_CLIPS partial horizontal-band updates (~0.3 ms for typing/cursor)
 *     and HDMI-QMS seamless 80 Hz (partial) / 60 Hz (full-scroll) switching.
 *   - Auto-rotation on clamshell slide-out (SW_KEYPAD_SLIDE: Landscape 800x480
 *     when open + kbd_backlight ON; Portrait 480x800 when closed + kbd_backlight OFF).
 *   - 4 built-in xterm-256color + 24-bit TrueColor PTY tabs with 800-line
 *     scrollback, alternate screen, DECSTBM scroll regions, UTF-8 + pixel-sharp
 *     procedural box-drawing / block elements / Braille spinners, and 4 embedded
 *     monospace fonts (6x10, 7x14, 8x16, 10x18).
 *   - Rhodium physical keyboard (htc-microp-ksc) with French AZERTY & US QWERTY
 *     layouts, sticky/lock Shift/Fn/Ctrl with hardware rhodium::caps & rhodium::fn
 *     LEDs, capacitive Zoom Bar scrollback / Fn+brightness, and touch status bar.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <grp.h>
#include <ifaddrs.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#include "rhodium-fonts.h"

#define PANEL_W 480
#define PANEL_H 800
#define STATUS_H 24
#define MAX_TABS 4
#define SCROLLBACK_LINES 800
#define MAX_COLS 140
#define MAX_ROWS 84

/* Orientation modes */
enum {
	ROT_PORTRAIT = 0,  /* 480x800 upright */
	ROT_LAND_CCW = 1,  /* 800x480 keyboard at bottom, earpiece left */
	ROT_LAND_CW  = 3,  /* 800x480 rotated 180 deg from CCW */
};

/* Cell attribute bits packed into upper 11 bits of cp_attr */
#define CP_MASK        0x001fffffU
#define ATTR_BOLD      (1U << 21)
#define ATTR_DIM       (1U << 22)
#define ATTR_ITALIC    (1U << 23)
#define ATTR_UNDERLINE (1U << 24)
#define ATTR_REVERSE   (1U << 25)
#define ATTR_CONCEAL   (1U << 26)

struct cell {
	uint32_t cp_attr;
	uint16_t fg;
	uint16_t bg;
};

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
	return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static uint16_t palette_256[256];
static uint16_t col_default_fg;
static uint16_t col_default_bg;
static uint16_t col_bar_bg;
static uint16_t col_bar_fg;
static uint16_t col_bar_accent;
static uint16_t col_bar_active;
static uint16_t col_bar_warn;
static uint16_t col_bar_dim;
static uint16_t col_cursor_bg;
static uint16_t col_cursor_fg;

static void init_palette(void)
{
	/* Tokyo Night inspired 16-color base */
	static const uint8_t base16[16][3] = {
		{  21,  22,  30 }, /* 0 black */
		{ 247, 118, 142 }, /* 1 red */
		{ 158, 206, 106 }, /* 2 green */
		{ 224, 175, 104 }, /* 3 yellow */
		{ 122, 162, 247 }, /* 4 blue */
		{ 187, 154, 247 }, /* 5 magenta */
		{ 125, 207, 255 }, /* 6 cyan */
		{ 169, 177, 214 }, /* 7 white */
		{  65,  72, 104 }, /* 8 bright black */
		{ 255, 137, 157 }, /* 9 bright red */
		{ 175, 224, 122 }, /* 10 bright green */
		{ 240, 198, 128 }, /* 11 bright yellow */
		{ 140, 178, 255 }, /* 12 bright blue */
		{ 202, 174, 255 }, /* 13 bright magenta */
		{ 150, 220, 255 }, /* 14 bright cyan */
		{ 220, 228, 250 }, /* 15 bright white */
	};
	for (int i = 0; i < 16; i++)
		palette_256[i] = rgb565(base16[i][0], base16[i][1], base16[i][2]);

	/* 6x6x6 xterm color cube */
	static const uint8_t steps[6] = { 0, 95, 135, 175, 215, 255 };
	for (int i = 0; i < 216; i++) {
		int r = steps[i / 36];
		int g = steps[(i / 6) % 6];
		int b = steps[i % 6];
		palette_256[16 + i] = rgb565(r, g, b);
	}
	/* 24-step grayscale */
	for (int i = 0; i < 24; i++) {
		uint8_t v = (uint8_t)(8 + i * 10);
		palette_256[232 + i] = rgb565(v, v, v);
	}

	col_default_bg = rgb565(22, 24, 34);
	col_default_fg = rgb565(202, 211, 245);
	col_bar_bg     = rgb565(32, 36, 54);
	col_bar_fg     = rgb565(205, 214, 244);
	col_bar_accent = rgb565(122, 162, 247);
	col_bar_active = rgb565(56, 70, 112);
	col_bar_warn   = rgb565(247, 118, 142);
	col_bar_dim    = rgb565(110, 120, 155);
	col_cursor_bg  = rgb565(125, 207, 255);
	col_cursor_fg  = rgb565(20, 22, 32);
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void write_sysfs_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	if (fd >= 0) {
		ssize_t r = write(fd, val, strlen(val));
		(void)r;
		close(fd);
	}
}

static int read_sysfs_int(const char *path, int fallback)
{
	char buf[64];
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return fallback;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return fallback;
	buf[n] = '\0';
	return atoi(buf);
}

/* ============================================================================
 * DRM / KMS Atomic Display Engine (MDP 3.0.7 + FB_DAMAGE_CLIPS + HDMI-QMS)
 * ============================================================================ */

struct drm_state {
	int fd;
	uint32_t conn_id;
	uint32_t crtc_id;
	uint32_t plane_id;
	/* Property IDs */
	uint32_t prop_conn_crtc_id;
	uint32_t prop_crtc_active;
	uint32_t prop_crtc_mode_id;
	uint32_t prop_plane_fb_id;
	uint32_t prop_plane_crtc_id;
	uint32_t prop_plane_src_x, prop_plane_src_y, prop_plane_src_w, prop_plane_src_h;
	uint32_t prop_plane_crtc_x, prop_plane_crtc_y, prop_plane_crtc_w, prop_plane_crtc_h;
	uint32_t prop_plane_damage;
	/* Refresh rate mode blob */
	uint32_t mode_blob;
	int target_hz;
	int cur_hz;
	/* Double-buffered DRM dumb buffers + cached RAM shadow buffer */
	uint32_t gem_handle[2];
	uint32_t fb_id[2];
	uint16_t *scanout[2];
	int cur_buf;
	int stale_min[2];
	int stale_max[2];
	uint32_t pitch;
	uint32_t stride_px;
	uint64_t map_size;
	uint16_t *fb; /* Cached RAM shadow buffer drawn to by CPU */
	/* Dirty tracking in physical panel Y coordinates [0..PANEL_H] */
	int dirty_py_min;
	int dirty_py_max;
	bool initialized;
	/* Stats */
	uint32_t partial_commits;
	uint32_t full_commits;
	uint32_t fast_hz_commits;
	uint32_t min_partial_us;
	uint32_t last_commit_us;
};

static uint32_t drm_find_prop(int fd, uint32_t obj_id, uint32_t obj_type,
			      const char *name)
{
	struct drm_mode_obj_get_properties gp;
	memset(&gp, 0, sizeof(gp));
	gp.obj_id = obj_id;
	gp.obj_type = obj_type;
	if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp) < 0 || !gp.count_props)
		return 0;

	uint32_t *props = calloc(gp.count_props, sizeof(uint32_t));
	uint64_t *vals = calloc(gp.count_props, sizeof(uint64_t));
	gp.props_ptr = (uint64_t)(uintptr_t)props;
	gp.prop_values_ptr = (uint64_t)(uintptr_t)vals;
	uint32_t found = 0;

	if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp) == 0) {
		for (uint32_t i = 0; i < gp.count_props; i++) {
			struct drm_mode_get_property p;
			memset(&p, 0, sizeof(p));
			p.prop_id = props[i];
			if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p) == 0) {
				if (strcmp(p.name, name) == 0) {
					found = p.prop_id;
					break;
				}
			}
		}
	}
	free(props);
	free(vals);
	return found;
}

static uint64_t drm_get_prop_val(int fd, uint32_t obj_id, uint32_t obj_type,
				 const char *name)
{
	struct drm_mode_obj_get_properties gp;
	memset(&gp, 0, sizeof(gp));
	gp.obj_id = obj_id;
	gp.obj_type = obj_type;
	if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp) < 0 || !gp.count_props)
		return 0;

	uint32_t *props = calloc(gp.count_props, sizeof(uint32_t));
	uint64_t *vals = calloc(gp.count_props, sizeof(uint64_t));
	gp.props_ptr = (uint64_t)(uintptr_t)props;
	gp.prop_values_ptr = (uint64_t)(uintptr_t)vals;
	uint64_t found = 0;

	if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp) == 0) {
		for (uint32_t i = 0; i < gp.count_props; i++) {
			struct drm_mode_get_property p;
			memset(&p, 0, sizeof(p));
			p.prop_id = props[i];
			if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p) == 0) {
				if (strcmp(p.name, name) == 0) {
					found = vals[i];
					break;
				}
			}
		}
	}
	free(props);
	free(vals);
	return found;
}

static uint32_t drm_create_blob(int fd, const void *data, uint32_t len)
{
	struct drm_mode_create_blob cb;
	memset(&cb, 0, sizeof(cb));
	cb.data = (uint64_t)(uintptr_t)data;
	cb.length = len;
	if (ioctl(fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &cb) < 0)
		return 0;
	return cb.blob_id;
}

static void drm_destroy_blob(int fd, uint32_t blob_id)
{
	if (!blob_id)
		return;
	struct drm_mode_destroy_blob db = { .blob_id = blob_id };
	ioctl(fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &db);
}

static int drm_init(struct drm_state *d, int want_hz)
{
	memset(d, 0, sizeof(*d));
	d->fd = -1;
	d->dirty_py_min = PANEL_H;
	d->dirty_py_max = 0;

	/* Only unlock >64 Hz modes if explicitly requested via --hz */
	if (want_hz > 64)
		write_sysfs_str("/sys/devices/platform/soc/aa200000.display/allow_partial_refresh_rates", "1\n");
	else
		write_sysfs_str("/sys/devices/platform/soc/aa200000.display/allow_partial_refresh_rates", "0\n");

	d->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (d->fd < 0) {
		perror("open /dev/dri/card0");
		return -1;
	}

	ioctl(d->fd, DRM_IOCTL_SET_MASTER, 0);

	struct drm_set_client_cap cap = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
	ioctl(d->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);
	cap.capability = DRM_CLIENT_CAP_ATOMIC;
	cap.value = 1;
	if (ioctl(d->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) < 0) {
		perror("DRM_CLIENT_CAP_ATOMIC");
		return -1;
	}

	/* Resources */
	struct drm_mode_card_res res;
	memset(&res, 0, sizeof(res));
	if (ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		perror("GETRESOURCES");
		return -1;
	}
	uint32_t *conns = calloc(res.count_connectors ? res.count_connectors : 1, 4);
	uint32_t *crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1, 4);
	uint32_t *fbs   = calloc(res.count_fbs ? res.count_fbs : 1, 4);
	uint32_t *encs  = calloc(res.count_encoders ? res.count_encoders : 1, 4);
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.crtc_id_ptr      = (uint64_t)(uintptr_t)crtcs;
	res.fb_id_ptr        = (uint64_t)(uintptr_t)fbs;
	res.encoder_id_ptr   = (uint64_t)(uintptr_t)encs;
	if (ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0 ||
	    !res.count_connectors || !res.count_crtcs) {
		free(conns); free(crtcs); free(fbs); free(encs);
		return -1;
	}
	d->conn_id = conns[0];
	d->crtc_id = crtcs[0];
	free(conns); free(crtcs); free(fbs); free(encs);

	/* Find primary plane */
	struct drm_mode_get_plane_res pres;
	memset(&pres, 0, sizeof(pres));
	if (ioctl(d->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres) == 0 && pres.count_planes) {
		uint32_t *planes = calloc(pres.count_planes, 4);
		pres.plane_id_ptr = (uint64_t)(uintptr_t)planes;
		if (ioctl(d->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres) == 0) {
			for (uint32_t i = 0; i < pres.count_planes; i++) {
				uint64_t type = drm_get_prop_val(d->fd, planes[i],
								 DRM_MODE_OBJECT_PLANE, "type");
				if (type == 1) { /* DRM_PLANE_TYPE_PRIMARY */
					d->plane_id = planes[i];
					break;
				}
			}
			if (!d->plane_id)
				d->plane_id = planes[0];
		}
		free(planes);
	}
	if (!d->plane_id)
		return -1;

	/* Connector modes */
	struct drm_mode_get_connector gc;
	memset(&gc, 0, sizeof(gc));
	gc.connector_id = d->conn_id;
	if (ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) < 0 || !gc.count_modes)
		return -1;
	struct drm_mode_modeinfo *modes = calloc(gc.count_modes, sizeof(*modes));
	uint32_t *cprops = calloc(gc.count_props ? gc.count_props : 1, 4);
	uint64_t *cpvals = calloc(gc.count_props ? gc.count_props : 1, 8);
	uint32_t *cencs  = calloc(gc.count_encoders ? gc.count_encoders : 1, 4);
	gc.modes_ptr       = (uint64_t)(uintptr_t)modes;
	gc.props_ptr       = (uint64_t)(uintptr_t)cprops;
	gc.prop_values_ptr = (uint64_t)(uintptr_t)cpvals;
	gc.encoders_ptr    = (uint64_t)(uintptr_t)cencs;
	ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc);

	struct drm_mode_modeinfo best_mode = modes[0];
	int best_diff = 9999;
	for (uint32_t i = 0; i < gc.count_modes; i++) {
		int hz = (int)modes[i].vrefresh;
		int diff = abs(hz - want_hz);
		if (diff < best_diff) {
			best_diff = diff;
			best_mode = modes[i];
		}
	}
	d->mode_blob = drm_create_blob(d->fd, &best_mode, sizeof(best_mode));
	d->target_hz = (int)best_mode.vrefresh;
	d->cur_hz = d->target_hz;
	free(modes); free(cprops); free(cpvals); free(cencs);

	/* Property IDs */
	d->prop_conn_crtc_id = drm_find_prop(d->fd, d->conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
	d->prop_crtc_active  = drm_find_prop(d->fd, d->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");
	d->prop_crtc_mode_id = drm_find_prop(d->fd, d->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
	d->prop_plane_fb_id  = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
	d->prop_plane_crtc_id = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
	d->prop_plane_src_x  = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X");
	d->prop_plane_src_y  = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y");
	d->prop_plane_src_w  = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W");
	d->prop_plane_src_h  = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H");
	d->prop_plane_crtc_x = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X");
	d->prop_plane_crtc_y = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
	d->prop_plane_crtc_w = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W");
	d->prop_plane_crtc_h = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H");
	d->prop_plane_damage = drm_find_prop(d->fd, d->plane_id, DRM_MODE_OBJECT_PLANE, "FB_DAMAGE_CLIPS");

	/* Create double-buffered 480x800 RGB565 dumb buffers + cached shadow buffer */
	for (int b = 0; b < 2; b++) {
		struct drm_mode_create_dumb cd;
		memset(&cd, 0, sizeof(cd));
		cd.width = PANEL_W;
		cd.height = PANEL_H;
		cd.bpp = 16;
		if (ioctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) < 0) {
			perror("CREATE_DUMB");
			return -1;
		}
		d->gem_handle[b] = cd.handle;
		d->pitch = cd.pitch;
		d->stride_px = cd.pitch / 2;
		d->map_size = cd.size;

		struct drm_mode_fb_cmd2 fb2;
		memset(&fb2, 0, sizeof(fb2));
		fb2.width = PANEL_W;
		fb2.height = PANEL_H;
		fb2.pixel_format = DRM_FORMAT_RGB565;
		fb2.handles[0] = cd.handle;
		fb2.pitches[0] = cd.pitch;
		if (ioctl(d->fd, DRM_IOCTL_MODE_ADDFB2, &fb2) < 0) {
			perror("ADDFB2");
			return -1;
		}
		d->fb_id[b] = fb2.fb_id;

		struct drm_mode_map_dumb md;
		memset(&md, 0, sizeof(md));
		md.handle = cd.handle;
		if (ioctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &md) < 0) {
			perror("MAP_DUMB");
			return -1;
		}
		d->scanout[b] = mmap(NULL, d->map_size, PROT_READ | PROT_WRITE,
				     MAP_SHARED, d->fd, md.offset);
		if (d->scanout[b] == MAP_FAILED) {
			perror("mmap dumb");
			return -1;
		}
		d->stale_min[b] = PANEL_H;
		d->stale_max[b] = 0;
	}

	d->fb = malloc((size_t)d->pitch * PANEL_H);
	if (!d->fb)
		return -1;

	/* Clear shadow + both scanout buffers to background color */
	for (uint32_t i = 0; i < d->stride_px * PANEL_H; i++)
		d->fb[i] = col_default_bg;
	memcpy(d->scanout[0], d->fb, (size_t)d->pitch * PANEL_H);
	memcpy(d->scanout[1], d->fb, (size_t)d->pitch * PANEL_H);
	d->cur_buf = 0;

	/* Initial atomic modeset */
	uint32_t objs[3] = { d->conn_id, d->crtc_id, d->plane_id };
	uint32_t cnts[3] = { 1, 2, 10 };
	uint32_t props[13] = {
		d->prop_conn_crtc_id,
		d->prop_crtc_active, d->prop_crtc_mode_id,
		d->prop_plane_fb_id, d->prop_plane_crtc_id,
		d->prop_plane_src_x, d->prop_plane_src_y,
		d->prop_plane_src_w, d->prop_plane_src_h,
		d->prop_plane_crtc_x, d->prop_plane_crtc_y,
		d->prop_plane_crtc_w, d->prop_plane_crtc_h,
	};
	uint64_t vals[13] = {
		d->crtc_id,
		1, d->mode_blob,
		d->fb_id[0], d->crtc_id,
		0, 0,
		(uint64_t)PANEL_W << 16, (uint64_t)PANEL_H << 16,
		0, 0,
		PANEL_W, PANEL_H,
	};
	struct drm_mode_atomic at;
	memset(&at, 0, sizeof(at));
	at.flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
	at.count_objs = 3;
	at.objs_ptr = (uint64_t)(uintptr_t)objs;
	at.count_props_ptr = (uint64_t)(uintptr_t)cnts;
	at.props_ptr = (uint64_t)(uintptr_t)props;
	at.prop_values_ptr = (uint64_t)(uintptr_t)vals;
	if (ioctl(d->fd, DRM_IOCTL_MODE_ATOMIC, &at) < 0) {
		perror("initial ATOMIC modeset");
		return -1;
	}
	d->initialized = true;
	return 0;
}

static void drm_mark_py(struct drm_state *d, int py1, int py2)
{
	if (py1 < 0) py1 = 0;
	if (py2 > PANEL_H) py2 = PANEL_H;
	if (py1 < py2) {
		if (py1 < d->dirty_py_min) d->dirty_py_min = py1;
		if (py2 > d->dirty_py_max) d->dirty_py_max = py2;
	}
}

static void drm_flush(struct drm_state *d)
{
	if (!d->initialized || d->dirty_py_min >= d->dirty_py_max)
		return;

	int py1 = d->dirty_py_min;
	int py2 = d->dirty_py_max;
	if (py1 < 0) py1 = 0;
	if (py2 > PANEL_H) py2 = PANEL_H;
	d->dirty_py_min = PANEL_H;
	d->dirty_py_max = 0;

	int band_h = py2 - py1;
	int front = d->cur_buf;
	int back = front ^ 1;

	/* Sync union of back buffer's stale region and current dirty band from shadow */
	int cp1 = py1, cp2 = py2;
	if (d->stale_min[back] < cp1) cp1 = d->stale_min[back];
	if (d->stale_max[back] > cp2) cp2 = d->stale_max[back];
	memcpy((uint8_t *)d->scanout[back] + (size_t)cp1 * d->pitch,
	       (const uint8_t *)d->fb + (size_t)cp1 * d->pitch,
	       (size_t)(cp2 - cp1) * d->pitch);
	d->stale_min[back] = PANEL_H;
	d->stale_max[back] = 0;
	if (py1 < d->stale_min[front]) d->stale_min[front] = py1;
	if (py2 > d->stale_max[front]) d->stale_max[front] = py2;

	struct drm_mode_rect rect = {
		.x1 = 0,
		.y1 = py1,
		.x2 = PANEL_W,
		.y2 = py2,
	};
	uint32_t dmg_blob = 0;
	if (d->prop_plane_damage)
		dmg_blob = drm_create_blob(d->fd, &rect, sizeof(rect));

	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);

	uint32_t objs[1] = { d->plane_id };
	uint32_t cnts[1] = { dmg_blob ? 2U : 1U };
	uint32_t props[2] = { d->prop_plane_fb_id, d->prop_plane_damage };
	uint64_t vals[2]  = { (uint64_t)d->fb_id[back], (uint64_t)dmg_blob };

	struct drm_mode_atomic at;
	memset(&at, 0, sizeof(at));
	at.flags = 0;
	at.count_objs = 1;
	at.objs_ptr = (uint64_t)(uintptr_t)objs;
	at.count_props_ptr = (uint64_t)(uintptr_t)cnts;
	at.props_ptr = (uint64_t)(uintptr_t)props;
	at.prop_values_ptr = (uint64_t)(uintptr_t)vals;
	ioctl(d->fd, DRM_IOCTL_MODE_ATOMIC, &at);
	d->cur_buf = back;

	clock_gettime(CLOCK_MONOTONIC, &t1);
	d->last_commit_us = (uint32_t)((t1.tv_sec - t0.tv_sec) * 1000000L +
				       (t1.tv_nsec - t0.tv_nsec) / 1000L);
	if (band_h < PANEL_H) {
		d->partial_commits++;
		if (!d->min_partial_us || d->last_commit_us < d->min_partial_us)
			d->min_partial_us = d->last_commit_us;
	} else {
		d->full_commits++;
	}

	if (dmg_blob)
		drm_destroy_blob(d->fd, dmg_blob);
}

static void drm_cleanup(struct drm_state *d)
{
	free(d->fb);
	d->fb = NULL;
	for (int b = 0; b < 2; b++) {
		if (d->scanout[b] && d->scanout[b] != MAP_FAILED)
			munmap(d->scanout[b], d->map_size);
	}
	if (d->fd >= 0) {
		drm_destroy_blob(d->fd, d->mode_blob);
		for (int b = 0; b < 2; b++) {
			if (d->fb_id[b])
				ioctl(d->fd, DRM_IOCTL_MODE_RMFB, &d->fb_id[b]);
			if (d->gem_handle[b]) {
				struct drm_mode_destroy_dumb dd = { .handle = d->gem_handle[b] };
				ioctl(d->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
			}
		}
		ioctl(d->fd, DRM_IOCTL_DROP_MASTER, 0);
		close(d->fd);
		d->fd = -1;
	}
}

/* ============================================================================
 * Fast Rotated Drawing Primitives + Procedural Unicode Box/Block/Braille
 * ============================================================================ */

static struct drm_state g_drm;
static int g_rot = ROT_LAND_CCW;
static int g_font_idx = 1; /* 0=6x10, 1=7x14 (114x32), 2=8x16 (100x28), 3=10x18 (80x25) */

static inline int screen_w(void) { return (g_rot == ROT_PORTRAIT) ? PANEL_W : PANEL_H; }
static inline int screen_h(void) { return (g_rot == ROT_PORTRAIT) ? PANEL_H : PANEL_W; }

static inline void put_px(int lx, int ly, uint16_t col)
{
	int px, py;
	if (g_rot == ROT_LAND_CCW) {
		px = (PANEL_W - 1) - ly;
		py = lx;
	} else if (g_rot == ROT_LAND_CW) {
		px = ly;
		py = (PANEL_H - 1) - lx;
	} else {
		px = lx;
		py = ly;
	}
	if ((unsigned)px < PANEL_W && (unsigned)py < PANEL_H)
		g_drm.fb[py * g_drm.stride_px + px] = col;
}

static void mark_logical_rect(int lx, int ly, int lw, int lh)
{
	if (g_rot == ROT_LAND_CCW) {
		drm_mark_py(&g_drm, lx, lx + lw);
	} else if (g_rot == ROT_LAND_CW) {
		drm_mark_py(&g_drm, PANEL_H - (lx + lw), PANEL_H - lx);
	} else {
		drm_mark_py(&g_drm, ly, ly + lh);
	}
}

static void fill_rect(int lx, int ly, int lw, int lh, uint16_t col)
{
	int sw = screen_w(), sh = screen_h();
	if (lx < 0) { lw += lx; lx = 0; }
	if (ly < 0) { lh += ly; ly = 0; }
	if (lx + lw > sw) lw = sw - lx;
	if (ly + lh > sh) lh = sh - ly;
	if (lw <= 0 || lh <= 0)
		return;

	uint16_t *fb = g_drm.fb;
	uint32_t stride = g_drm.stride_px;

	if (g_rot == ROT_LAND_CCW) {
		int px0 = (PANEL_W - 1) - (ly + lh - 1);
		for (int x = 0; x < lw; x++) {
			uint16_t *row = fb + (lx + x) * stride + px0;
			for (int k = 0; k < lh; k++)
				row[k] = col;
		}
		drm_mark_py(&g_drm, lx, lx + lw);
	} else if (g_rot == ROT_LAND_CW) {
		for (int x = 0; x < lw; x++) {
			uint16_t *row = fb + ((PANEL_H - 1) - (lx + x)) * stride + ly;
			for (int k = 0; k < lh; k++)
				row[k] = col;
		}
		drm_mark_py(&g_drm, PANEL_H - (lx + lw), PANEL_H - lx);
	} else {
		for (int y = 0; y < lh; y++) {
			uint16_t *row = fb + (ly + y) * stride + lx;
			for (int x = 0; x < lw; x++)
				row[x] = col;
		}
		drm_mark_py(&g_drm, ly, ly + lh);
	}
}

/* Map common Unicode codepoints to CP437 byte if supported by kernel fonts */
static int unicode_to_cp437(uint32_t cp)
{
	if (cp < 0x80)
		return (int)cp;
	switch (cp) {
	case 0x00c7: return 0x80; /* Ç */
	case 0x00fc: return 0x81; /* ü */
	case 0x00e9: return 0x82; /* é */
	case 0x00e2: return 0x83; /* â */
	case 0x00e4: return 0x84; /* ä */
	case 0x00e0: return 0x85; /* à */
	case 0x00e5: return 0x86; /* å */
	case 0x00e7: return 0x87; /* ç */
	case 0x00ea: return 0x88; /* ê */
	case 0x00eb: return 0x89; /* ë */
	case 0x00e8: return 0x8a; /* è */
	case 0x00ef: return 0x8b; /* ï */
	case 0x00ee: return 0x8c; /* î */
	case 0x00ec: return 0x8d; /* ì */
	case 0x00c4: return 0x8e; /* Ä */
	case 0x00c5: return 0x8f; /* Å */
	case 0x00c9: return 0x90; /* É */
	case 0x00e6: return 0x91; /* æ */
	case 0x00c6: return 0x92; /* Æ */
	case 0x00f4: return 0x93; /* ô */
	case 0x00f6: return 0x94; /* ö */
	case 0x00f2: return 0x95; /* ò */
	case 0x00fb: return 0x96; /* û */
	case 0x00f9: return 0x97; /* ù */
	case 0x00ff: return 0x98; /* ÿ */
	case 0x00d6: return 0x99; /* Ö */
	case 0x00dc: return 0x9a; /* Ü */
	case 0x00a3: return 0x9c; /* £ */
	case 0x00b0: return 0xf8; /* ° */
	case 0x00b1: return 0xf1; /* ± */
	case 0x00b7: return 0xfa; /* · */
	case 0x00ab: return 0xae; /* « */
	case 0x00bb: return 0xaf; /* » */
	case 0x2022: return 0x07; /* • */
	case 0x2190: return 0x1b; /* ← */
	case 0x2191: return 0x18; /* ↑ */
	case 0x2192: return 0x1a; /* → */
	case 0x2193: return 0x19; /* ↓ */
	case 0x25b8: case 0x25ba: case 0x276f: return 0x10; /* ▸ ► ❯ */
	case 0x25c2: case 0x25c4: return 0x11; /* ◂ ◄ */
	case 0x25b4: case 0x25b2: return 0x1e; /* ▴ ▲ */
	case 0x25be: case 0x25bc: return 0x1f; /* ▾ ▼ */
	case 0x2713: case 0x2714: return 'v';  /* ✓ ✔ */
	case 0x2717: case 0x2718: return 'x';  /* ✗ ✘ */
	case 0x2026: return '.';  /* … */
	case 0x2013: case 0x2014: return '-';  /* – — */
	case 0x2018: case 0x2019: return '\'';
	case 0x201c: case 0x201d: return '"';
	default: return -1;
	}
}

/* Procedural pixel-perfect rendering for Box Drawing, Block Elements, and Braille */
static bool draw_unicode_procedural(int lx, int ly, int cw, int ch,
				    uint32_t cp, uint16_t fg, uint16_t bg)
{
	/* Braille Patterns U+2800..U+28FF (used by agent/CLI spinners & sparklines) */
	if (cp >= 0x2800 && cp <= 0x28ff) {
		fill_rect(lx, ly, cw, ch, bg);
		uint8_t bits = (uint8_t)(cp - 0x2800);
		if (!bits)
			return true;
		static const uint8_t bx[8] = { 0, 0, 0, 1, 1, 1, 0, 1 };
		static const uint8_t by[8] = { 0, 1, 2, 0, 1, 2, 3, 3 };
		int dw = (cw >= 8) ? 2 : 1;
		int dh = (ch >= 12) ? 2 : 1;
		for (int i = 0; i < 8; i++) {
			if (bits & (1 << i)) {
				int px = lx + 1 + bx[i] * ((cw - 2) / 2);
				int py = ly + 1 + by[i] * ((ch - 2) / 4);
				fill_rect(px, py, dw, dh, fg);
			}
		}
		return true;
	}

	/* Block Elements U+2580..U+259F */
	if (cp >= 0x2580 && cp <= 0x259f) {
		fill_rect(lx, ly, cw, ch, bg);
		if (cp == 0x2588) { /* Full block █ */
			fill_rect(lx, ly, cw, ch, fg);
		} else if (cp == 0x2580) { /* Upper half ▀ */
			fill_rect(lx, ly, cw, ch / 2, fg);
		} else if (cp >= 0x2581 && cp <= 0x2587) { /* Lower 1/8..7/8 */
			int h = ((int)(cp - 0x2580) * ch + 4) / 8;
			if (h < 1) h = 1;
			fill_rect(lx, ly + ch - h, cw, h, fg);
		} else if (cp >= 0x2589 && cp <= 0x258f) { /* Left 7/8..1/8 */
			int w = ((int)(0x2590 - cp) * cw + 4) / 8;
			if (w < 1) w = 1;
			fill_rect(lx, ly, w, ch, fg);
		} else if (cp == 0x2590) { /* Right half ▐ */
			fill_rect(lx + cw / 2, ly, cw - cw / 2, ch, fg);
		} else if (cp >= 0x2591 && cp <= 0x2593) { /* Shades ░ ▒ ▓ */
			int lvl = (int)(cp - 0x2590); /* 1, 2, 3 */
			for (int y = 0; y < ch; y++) {
				for (int x = 0; x < cw; x++) {
					bool on = (lvl == 1) ? (((x + y) & 3) == 0) :
						  (lvl == 2) ? (((x + y) & 1) == 0) :
							       (((x + y) & 3) != 0);
					if (on)
						put_px(lx + x, ly + y, fg);
				}
			}
			mark_logical_rect(lx, ly, cw, ch);
		} else {
			fill_rect(lx + 1, ly + 1, cw - 2, ch - 2, fg);
		}
		return true;
	}

	/* Box Drawing U+2500..U+257F */
	if (cp >= 0x2500 && cp <= 0x257f) {
		fill_rect(lx, ly, cw, ch, bg);
		/* Directions bitmask: 1=left, 2=right, 4=up, 8=down; double=16 */
		uint8_t m = 0;
		switch (cp) {
		case 0x2500: case 0x2501: case 0x2504: case 0x2505: case 0x2508: case 0x2509: m = 1 | 2; break;
		case 0x2502: case 0x2503: case 0x2506: case 0x2507: case 0x250a: case 0x250b: m = 4 | 8; break;
		case 0x250c: case 0x250d: case 0x250e: case 0x250f: case 0x256d: m = 2 | 8; break;
		case 0x2510: case 0x2511: case 0x2512: case 0x2513: case 0x256e: m = 1 | 8; break;
		case 0x2514: case 0x2515: case 0x2516: case 0x2517: case 0x2570: m = 2 | 4; break;
		case 0x2518: case 0x2519: case 0x251a: case 0x251b: case 0x256f: m = 1 | 4; break;
		case 0x251c: case 0x251d: case 0x251e: case 0x251f: case 0x2520: case 0x2521: case 0x2522: case 0x2523: m = 4 | 8 | 2; break;
		case 0x2524: case 0x2525: case 0x2526: case 0x2527: case 0x2528: case 0x2529: case 0x252a: case 0x252b: m = 4 | 8 | 1; break;
		case 0x252c: case 0x252d: case 0x252e: case 0x252f: case 0x2530: case 0x2531: case 0x2532: case 0x2533: m = 1 | 2 | 8; break;
		case 0x2534: case 0x2535: case 0x2536: case 0x2537: case 0x2538: case 0x2539: case 0x253a: case 0x253b: m = 1 | 2 | 4; break;
		case 0x253c: case 0x253d: case 0x253e: case 0x253f: case 0x2540: case 0x2541: case 0x2542: case 0x254b: m = 1 | 2 | 4 | 8; break;
		case 0x2550: m = 1 | 2 | 16; break;
		case 0x2551: m = 4 | 8 | 16; break;
		case 0x2552: case 0x2553: case 0x2554: m = 2 | 8 | 16; break;
		case 0x2555: case 0x2556: case 0x2557: m = 1 | 8 | 16; break;
		case 0x2558: case 0x2559: case 0x255a: m = 2 | 4 | 16; break;
		case 0x255b: case 0x255c: case 0x255d: m = 1 | 4 | 16; break;
		case 0x255e: case 0x255f: case 0x2560: m = 4 | 8 | 2 | 16; break;
		case 0x2561: case 0x2562: case 0x2563: m = 4 | 8 | 1 | 16; break;
		case 0x2564: case 0x2565: case 0x2566: m = 1 | 2 | 8 | 16; break;
		case 0x2567: case 0x2568: case 0x2569: m = 1 | 2 | 4 | 16; break;
		case 0x256a: case 0x256b: case 0x256c: m = 1 | 2 | 4 | 8 | 16; break;
		case 0x2574: case 0x2578: m = 1; break;
		case 0x2575: case 0x2579: m = 4; break;
		case 0x2576: case 0x257a: m = 2; break;
		case 0x2577: case 0x257b: m = 8; break;
		default: m = 1 | 2; break;
		}
		int mx = cw / 2;
		int my = ch / 2;
		int th = (m & 16) ? 2 : 1;
		if (m & 1) fill_rect(lx, ly + my, mx + 1, th, fg);
		if (m & 2) fill_rect(lx + mx, ly + my, cw - mx, th, fg);
		if (m & 4) fill_rect(lx + mx, ly, th, my + 1, fg);
		if (m & 8) fill_rect(lx + mx, ly + my, th, ch - my, fg);
		return true;
	}
	return false;
}

static void draw_glyph(int lx, int ly, const struct rhodium_font *f,
		       uint32_t cp, uint16_t fg, uint16_t bg,
		       bool bold, bool underline)
{
	int cw = f->w, ch = f->h;

	if (cp == 0 || cp == ' ') {
		fill_rect(lx, ly, cw, ch, bg);
		if (underline)
			fill_rect(lx, ly + ch - 1, cw, 1, fg);
		return;
	}

	if (cp >= 0x2500 && draw_unicode_procedural(lx, ly, cw, ch, cp, fg, bg)) {
		if (underline)
			fill_rect(lx, ly + ch - 1, cw, 1, fg);
		return;
	}

	int idx = unicode_to_cp437(cp);
	if (idx < 0 || idx > 255)
		idx = '?';

	const uint8_t *g = f->data + idx * ch * f->bpr;
	uint16_t *fb = g_drm.fb;
	uint32_t stride = g_drm.stride_px;

	if (g_rot == ROT_LAND_CCW) {
		int px_base = (PANEL_W - 1) - ly;
		for (int gx = 0; gx < cw; gx++) {
			uint16_t *dst = fb + (lx + gx) * stride;
			int bit = 7 - (gx & 7);
			int boff = gx >> 3;
			int pbit = 7 - ((gx - 1) & 7);
			int pboff = (gx - 1) >> 3;
			for (int gy = 0; gy < ch; gy++) {
				const uint8_t *row = g + gy * f->bpr;
				bool on = (row[boff] >> bit) & 1;
				if (!on && bold && gx > 0)
					on = (row[pboff] >> pbit) & 1;
				if (underline && gy == ch - 1)
					on = true;
				dst[px_base - gy] = on ? fg : bg;
			}
		}
		drm_mark_py(&g_drm, lx, lx + cw);
	} else if (g_rot == ROT_LAND_CW) {
		for (int gx = 0; gx < cw; gx++) {
			uint16_t *dst = fb + ((PANEL_H - 1) - (lx + gx)) * stride + ly;
			int bit = 7 - (gx & 7);
			int boff = gx >> 3;
			int pbit = 7 - ((gx - 1) & 7);
			int pboff = (gx - 1) >> 3;
			for (int gy = 0; gy < ch; gy++) {
				const uint8_t *row = g + gy * f->bpr;
				bool on = (row[boff] >> bit) & 1;
				if (!on && bold && gx > 0)
					on = (row[pboff] >> pbit) & 1;
				if (underline && gy == ch - 1)
					on = true;
				dst[gy] = on ? fg : bg;
			}
		}
		drm_mark_py(&g_drm, PANEL_H - (lx + cw), PANEL_H - lx);
	} else {
		for (int gy = 0; gy < ch; gy++) {
			const uint8_t *row = g + gy * f->bpr;
			uint16_t *dst = fb + (ly + gy) * stride + lx;
			for (int gx = 0; gx < cw; gx++) {
				bool on = (row[gx >> 3] >> (7 - (gx & 7))) & 1;
				if (!on && bold && gx > 0)
					on = (row[(gx - 1) >> 3] >> (7 - ((gx - 1) & 7))) & 1;
				if (underline && gy == ch - 1)
					on = true;
				dst[gx] = on ? fg : bg;
			}
		}
		drm_mark_py(&g_drm, ly, ly + ch);
	}
}

static void draw_text_fixed(int lx, int ly, const struct rhodium_font *f,
			    const char *s, uint16_t fg, uint16_t bg, bool bold)
{
	int sw = screen_w();
	while (*s && lx + f->w <= sw) {
		draw_glyph(lx, ly, f, (uint8_t)*s++, fg, bg, bold, false);
		lx += f->w;
	}
}

/* ============================================================================
 * VT100 / xterm-256color Terminal Emulator + Scrollback + 4 PTY Tabs
 * ============================================================================ */

enum parse_state {
	PS_NORMAL = 0,
	PS_ESC,
	PS_ESC_CHARSET,
	PS_CSI,
	PS_OSC,
	PS_OSC_ESC,
};

struct vterm {
	bool active;
	int master_fd;
	pid_t child_pid;
	int cols, rows;
	struct cell *grid;
	struct cell *alt_grid;
	uint8_t *dirty;
	/* Scrollback ring buffer */
	struct cell *sb;
	int sb_head;   /* next write slot */
	int sb_count;  /* valid lines in ring (0..SCROLLBACK_LINES) */
	int sb_view;   /* lines scrolled up (0 = live bottom) */
	/* Cursor & saved cursor */
	int cx, cy;
	int saved_cx, saved_cy;
	bool wrap_pending;
	/* Scroll region [scroll_top..scroll_bot] inclusive */
	int scroll_top, scroll_bot;
	/* Current SGR state */
	uint16_t fg, bg;
	uint32_t attr;
	bool fg_is_default, bg_is_default;
	int fg_ansi_idx; /* 0..7 if standard ANSI color (for bold->bright) */
	/* Modes */
	bool alt_screen;
	bool cursor_visible;
	bool app_cursor;
	bool auto_wrap;
	bool bracketed_paste;
	bool mouse_sgr;
	bool mouse_btn;
	bool dec_gfx;
	bool full_redraw;
	/* Parser state */
	enum parse_state pstate;
	uint32_t utf8_cp;
	int utf8_rem;
	int csi_params[16];
	int csi_nparam;
	bool csi_priv;
	char osc_buf[128];
	int osc_len;
	char title[64];
	/* Previous rendered cursor position */
	int prev_cx, prev_cy;
	bool prev_cursor_drawn;
};

static struct vterm g_tabs[MAX_TABS];
static int g_cur_tab = 0;

static inline struct cell blank_cell(struct vterm *t)
{
	struct cell c = {
		.cp_attr = ' ',
		.fg = t ? t->fg : col_default_fg,
		.bg = t ? t->bg : col_default_bg,
	};
	return c;
}

static void vterm_clear_row(struct vterm *t, int r)
{
	struct cell b = blank_cell(t);
	for (int c = 0; c < t->cols; c++) {
		t->grid[r * t->cols + c] = b;
		t->dirty[r * t->cols + c] = 1;
	}
}

static void vterm_push_scrollback(struct vterm *t, int r)
{
	if (t->alt_screen || !t->sb)
		return;
	struct cell *dst = t->sb + t->sb_head * MAX_COLS;
	struct cell b = { .cp_attr = ' ', .fg = col_default_fg, .bg = col_default_bg };
	int n = t->cols < MAX_COLS ? t->cols : MAX_COLS;
	memcpy(dst, t->grid + r * t->cols, n * sizeof(struct cell));
	for (int c = n; c < MAX_COLS; c++)
		dst[c] = b;
	t->sb_head = (t->sb_head + 1) % SCROLLBACK_LINES;
	if (t->sb_count < SCROLLBACK_LINES)
		t->sb_count++;
	if (t->sb_view > 0 && t->sb_view < t->sb_count)
		t->sb_view++;
}

static void vterm_scroll_up(struct vterm *t, int top, int bot, int n)
{
	if (n <= 0 || top > bot)
		return;
	if (n > bot - top + 1)
		n = bot - top + 1;
	if (top == 0 && bot == t->rows - 1) {
		for (int i = 0; i < n; i++)
			vterm_push_scrollback(t, i);
	}
	int move_rows = (bot - top + 1) - n;
	if (move_rows > 0) {
		memmove(t->grid + top * t->cols,
			t->grid + (top + n) * t->cols,
			(size_t)move_rows * t->cols * sizeof(struct cell));
	}
	for (int r = bot - n + 1; r <= bot; r++)
		vterm_clear_row(t, r);
	memset(t->dirty + top * t->cols, 1, (size_t)(bot - top + 1) * t->cols);
}

static void vterm_scroll_down(struct vterm *t, int top, int bot, int n)
{
	if (n <= 0 || top > bot)
		return;
	if (n > bot - top + 1)
		n = bot - top + 1;
	int move_rows = (bot - top + 1) - n;
	if (move_rows > 0) {
		memmove(t->grid + (top + n) * t->cols,
			t->grid + top * t->cols,
			(size_t)move_rows * t->cols * sizeof(struct cell));
	}
	for (int r = top; r < top + n; r++)
		vterm_clear_row(t, r);
	memset(t->dirty + top * t->cols, 1, (size_t)(bot - top + 1) * t->cols);
}

static void vterm_resize(struct vterm *t, int new_cols, int new_rows)
{
	if (new_cols < 10) new_cols = 10;
	if (new_rows < 4) new_rows = 4;
	if (new_cols > MAX_COLS) new_cols = MAX_COLS;
	if (new_rows > MAX_ROWS) new_rows = MAX_ROWS;

	struct cell *ng = calloc((size_t)new_cols * new_rows, sizeof(struct cell));
	struct cell *na = calloc((size_t)new_cols * new_rows, sizeof(struct cell));
	uint8_t *nd = malloc((size_t)new_cols * new_rows);
	struct cell b = { .cp_attr = ' ', .fg = col_default_fg, .bg = col_default_bg };
	for (int i = 0; i < new_cols * new_rows; i++) {
		ng[i] = b;
		na[i] = b;
	}
	memset(nd, 1, (size_t)new_cols * new_rows);

	if (t->grid) {
		int cr = t->rows < new_rows ? t->rows : new_rows;
		int cc = t->cols < new_cols ? t->cols : new_cols;
		for (int r = 0; r < cr; r++) {
			memcpy(ng + r * new_cols, t->grid + r * t->cols, cc * sizeof(struct cell));
			if (t->alt_grid)
				memcpy(na + r * new_cols, t->alt_grid + r * t->cols, cc * sizeof(struct cell));
		}
		free(t->grid);
		free(t->alt_grid);
		free(t->dirty);
	}

	t->grid = ng;
	t->alt_grid = na;
	t->dirty = nd;
	t->cols = new_cols;
	t->rows = new_rows;
	t->scroll_top = 0;
	t->scroll_bot = new_rows - 1;
	if (t->cx >= new_cols) t->cx = new_cols - 1;
	if (t->cy >= new_rows) t->cy = new_rows - 1;
	t->wrap_pending = false;
	t->full_redraw = true;

	if (t->master_fd >= 0) {
		struct winsize ws = {
			.ws_row = (unsigned short)new_rows,
			.ws_col = (unsigned short)new_cols,
			.ws_xpixel = (unsigned short)screen_w(),
			.ws_ypixel = (unsigned short)(screen_h() - STATUS_H),
		};
		ioctl(t->master_fd, TIOCSWINSZ, &ws);
	}
}

static const char *g_user = "phh";

/* Parse /etc/passwd and /etc/group directly (safe in static glibc without NSS) */
static bool lookup_user_passwd(const char *user, uid_t *out_uid, gid_t *out_gid,
			       char *out_home, size_t home_sz,
			       char *out_shell, size_t shell_sz)
{
	FILE *f = fopen("/etc/passwd", "r");
	if (!f)
		return false;
	char line[512];
	bool found = false;
	while (fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n');
		if (nl) *nl = '\0';
		char *p = line;
		char *name = strsep(&p, ":");
		(void)strsep(&p, ":"); /* pw */
		char *uid_s = strsep(&p, ":");
		char *gid_s = strsep(&p, ":");
		(void)strsep(&p, ":"); /* gecos */
		char *home = strsep(&p, ":");
		char *shell = strsep(&p, ":");
		if (name && uid_s && gid_s && home && strcmp(name, user) == 0) {
			*out_uid = (uid_t)strtoul(uid_s, NULL, 10);
			*out_gid = (gid_t)strtoul(gid_s, NULL, 10);
			snprintf(out_home, home_sz, "%s", home);
			snprintf(out_shell, shell_sz, "%s",
				 (shell && shell[0]) ? shell : "/bin/bash");
			found = true;
			break;
		}
	}
	fclose(f);
	return found;
}

static int lookup_user_groups(const char *user, gid_t primary_gid,
			      gid_t *gids, int max_gids)
{
	int n = 0;
	if (max_gids > 0)
		gids[n++] = primary_gid;
	FILE *f = fopen("/etc/group", "r");
	if (!f)
		return n;
	char line[1024];
	while (fgets(line, sizeof(line), f) && n < max_gids) {
		char *nl = strchr(line, '\n');
		if (nl) *nl = '\0';
		char *p = line;
		(void)strsep(&p, ":"); /* name */
		(void)strsep(&p, ":"); /* pw */
		char *gid_s = strsep(&p, ":");
		char *members = strsep(&p, ":");
		if (!gid_s || !members || !members[0])
			continue;
		gid_t gid = (gid_t)strtoul(gid_s, NULL, 10);
		if (gid == primary_gid)
			continue;
		char *m;
		while ((m = strsep(&members, ",")) != NULL) {
			if (strcmp(m, user) == 0) {
				gids[n++] = gid;
				break;
			}
		}
	}
	fclose(f);
	return n;
}

static int vterm_spawn(struct vterm *t, int cols, int rows, const char *shell_cmd)
{
	memset(t, 0, sizeof(*t));
	t->master_fd = -1;
	t->fg = col_default_fg;
	t->bg = col_default_bg;
	t->fg_is_default = true;
	t->bg_is_default = true;
	t->fg_ansi_idx = -1;
	t->cursor_visible = true;
	t->auto_wrap = true;
	t->sb = calloc((size_t)SCROLLBACK_LINES * MAX_COLS, sizeof(struct cell));

	uid_t uid = 0;
	gid_t gid = 0;
	char home[128] = "/root";
	char shell[128] = "/bin/bash";
	const char *user = "root";
	gid_t supp_gids[32];
	int n_supp = 0;

	if (g_user && g_user[0] &&
	    lookup_user_passwd(g_user, &uid, &gid, home, sizeof(home),
			       shell, sizeof(shell))) {
		user = g_user;
		n_supp = lookup_user_groups(user, gid, supp_gids, 32);
	}
	snprintf(t->title, sizeof(t->title), "%s@rhodium", user);

	vterm_resize(t, cols, rows);

	struct winsize ws = {
		.ws_row = (unsigned short)rows,
		.ws_col = (unsigned short)cols,
		.ws_xpixel = (unsigned short)screen_w(),
		.ws_ypixel = (unsigned short)(screen_h() - STATUS_H),
	};
	int master = -1;
	pid_t pid = forkpty(&master, NULL, NULL, &ws);
	if (pid < 0) {
		perror("forkpty");
		return -1;
	}
	if (pid == 0) {
		/* Child shell: drop privileges cleanly to target user */
		if (uid != 0 || gid != 0) {
			if (fchown(0, uid, gid) != 0) {}
			if (n_supp > 0 && setgroups((size_t)n_supp, supp_gids) != 0) {}
			if (setgid(gid) != 0) {}
			if (setuid(uid) != 0) {}
		}
		setenv("TERM", "xterm-256color", 1);
		setenv("COLORTERM", "truecolor", 1);
		setenv("LANG", "C.UTF-8", 1);
		setenv("HOME", home, 1);
		setenv("USER", user, 1);
		setenv("LOGNAME", user, 1);
		setenv("SHELL", shell, 1);
		setenv("PATH", uid == 0 ?
		       "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin" :
		       "/usr/local/bin:/usr/bin:/bin:/usr/local/games:/usr/games", 1);
		if (chdir(home) != 0) {
			if (chdir("/") != 0) {}
		}
		if (shell_cmd && shell_cmd[0]) {
			execl(shell, shell, "-c", shell_cmd, NULL);
		} else {
			char argv0[140];
			const char *base = strrchr(shell, '/');
			snprintf(argv0, sizeof(argv0), "-%s", base ? base + 1 : shell);
			execl(shell, argv0, "-l", NULL);
			execl("/bin/sh", "-sh", NULL);
		}
		_exit(127);
	}

	int fl = fcntl(master, F_GETFL, 0);
	fcntl(master, F_SETFL, fl | O_NONBLOCK);
	t->master_fd = master;
	t->child_pid = pid;
	t->active = true;
	return 0;
}

static void vterm_write_pty(struct vterm *t, const void *buf, size_t len)
{
	if (!t->active || t->master_fd < 0 || !len)
		return;
	if (t->sb_view != 0) {
		t->sb_view = 0;
		t->full_redraw = true;
	}
	ssize_t r = write(t->master_fd, buf, len);
	(void)r;
}

static uint32_t dec_gfx_map(uint32_t cp)
{
	switch (cp) {
	case 'j': return 0x2518; /* ┘ */
	case 'k': return 0x2510; /* ┐ */
	case 'l': return 0x250c; /* ┌ */
	case 'm': return 0x2514; /* └ */
	case 'n': return 0x253c; /* ┼ */
	case 'q': return 0x2500; /* ─ */
	case 't': return 0x251c; /* ├ */
	case 'u': return 0x2524; /* ┤ */
	case 'v': return 0x2534; /* ┴ */
	case 'w': return 0x252c; /* ┬ */
	case 'x': return 0x2502; /* │ */
	case 'a': return 0x2592; /* ▒ */
	case '`': return 0x25c6; /* ◆ */
	case '~': return 0x00b7; /* · */
	default: return cp;
	}
}

static void vterm_put_cp(struct vterm *t, uint32_t cp)
{
	if (t->dec_gfx && cp >= 0x60 && cp <= 0x7e)
		cp = dec_gfx_map(cp);

	if (t->wrap_pending) {
		t->cx = 0;
		t->wrap_pending = false;
		if (t->cy == t->scroll_bot)
			vterm_scroll_up(t, t->scroll_top, t->scroll_bot, 1);
		else if (t->cy < t->rows - 1)
			t->cy++;
	}

	uint16_t fg = t->fg;
	if ((t->attr & ATTR_BOLD) && t->fg_ansi_idx >= 0 && t->fg_ansi_idx < 8)
		fg = palette_256[t->fg_ansi_idx + 8];

	struct cell c = {
		.cp_attr = (cp & CP_MASK) | t->attr,
		.fg = fg,
		.bg = t->bg,
	};
	int idx = t->cy * t->cols + t->cx;
	t->grid[idx] = c;
	t->dirty[idx] = 1;

	if (t->cx == t->cols - 1) {
		if (t->auto_wrap)
			t->wrap_pending = true;
	} else {
		t->cx++;
	}
}

static void vterm_handle_sgr(struct vterm *t)
{
	int n = t->csi_nparam;
	if (n == 0) {
		t->csi_params[0] = 0;
		n = 1;
	}
	for (int i = 0; i < n; i++) {
		int p = t->csi_params[i];
		if (p == 0) {
			t->fg = col_default_fg;
			t->bg = col_default_bg;
			t->attr = 0;
			t->fg_is_default = true;
			t->bg_is_default = true;
			t->fg_ansi_idx = -1;
		} else if (p == 1) {
			t->attr |= ATTR_BOLD;
		} else if (p == 2) {
			t->attr |= ATTR_DIM;
		} else if (p == 3) {
			t->attr |= ATTR_ITALIC;
		} else if (p == 4) {
			t->attr |= ATTR_UNDERLINE;
		} else if (p == 7) {
			t->attr |= ATTR_REVERSE;
		} else if (p == 8) {
			t->attr |= ATTR_CONCEAL;
		} else if (p == 21 || p == 22) {
			t->attr &= ~(ATTR_BOLD | ATTR_DIM);
		} else if (p == 23) {
			t->attr &= ~ATTR_ITALIC;
		} else if (p == 24) {
			t->attr &= ~ATTR_UNDERLINE;
		} else if (p == 27) {
			t->attr &= ~ATTR_REVERSE;
		} else if (p == 28) {
			t->attr &= ~ATTR_CONCEAL;
		} else if (p >= 30 && p <= 37) {
			t->fg = palette_256[p - 30];
			t->fg_is_default = false;
			t->fg_ansi_idx = p - 30;
		} else if (p == 38 && i + 1 < n) {
			if (t->csi_params[i + 1] == 5 && i + 2 < n) {
				int idx = t->csi_params[i + 2] & 0xff;
				t->fg = palette_256[idx];
				t->fg_is_default = false;
				t->fg_ansi_idx = -1;
				i += 2;
			} else if (t->csi_params[i + 1] == 2 && i + 4 < n) {
				t->fg = rgb565((uint8_t)t->csi_params[i + 2],
					       (uint8_t)t->csi_params[i + 3],
					       (uint8_t)t->csi_params[i + 4]);
				t->fg_is_default = false;
				t->fg_ansi_idx = -1;
				i += 4;
			}
		} else if (p == 39) {
			t->fg = col_default_fg;
			t->fg_is_default = true;
			t->fg_ansi_idx = -1;
		} else if (p >= 40 && p <= 47) {
			t->bg = palette_256[p - 40];
			t->bg_is_default = false;
		} else if (p == 48 && i + 1 < n) {
			if (t->csi_params[i + 1] == 5 && i + 2 < n) {
				int idx = t->csi_params[i + 2] & 0xff;
				t->bg = palette_256[idx];
				t->bg_is_default = false;
				i += 2;
			} else if (t->csi_params[i + 1] == 2 && i + 4 < n) {
				t->bg = rgb565((uint8_t)t->csi_params[i + 2],
					       (uint8_t)t->csi_params[i + 3],
					       (uint8_t)t->csi_params[i + 4]);
				t->bg_is_default = false;
				i += 4;
			}
		} else if (p == 49) {
			t->bg = col_default_bg;
			t->bg_is_default = true;
		} else if (p >= 90 && p <= 97) {
			t->fg = palette_256[8 + (p - 90)];
			t->fg_is_default = false;
			t->fg_ansi_idx = -1;
		} else if (p >= 100 && p <= 107) {
			t->bg = palette_256[8 + (p - 100)];
			t->bg_is_default = false;
		}
	}
}

static void vterm_swap_alt(struct vterm *t, bool enter)
{
	if (enter == t->alt_screen)
		return;
	struct cell *tmp = t->grid;
	t->grid = t->alt_grid;
	t->alt_grid = tmp;
	t->alt_screen = enter;
	if (enter) {
		t->saved_cx = t->cx;
		t->saved_cy = t->cy;
		for (int r = 0; r < t->rows; r++)
			vterm_clear_row(t, r);
		t->cx = 0;
		t->cy = 0;
		t->sb_view = 0;
	} else {
		t->cx = t->saved_cx;
		t->cy = t->saved_cy;
		if (t->cx >= t->cols) t->cx = t->cols - 1;
		if (t->cy >= t->rows) t->cy = t->rows - 1;
	}
	t->wrap_pending = false;
	t->scroll_top = 0;
	t->scroll_bot = t->rows - 1;
	t->full_redraw = true;
}

static void vterm_handle_csi(struct vterm *t, char ch)
{
	int p0 = (t->csi_nparam >= 1) ? t->csi_params[0] : 0;
	int p1 = (t->csi_nparam >= 2) ? t->csi_params[1] : 0;
	int n1 = (p0 > 0) ? p0 : 1;

	if (t->csi_priv) {
		bool set = (ch == 'h');
		if (ch == 'h' || ch == 'l') {
			for (int i = 0; i < (t->csi_nparam ? t->csi_nparam : 1); i++) {
				int m = t->csi_params[i];
				switch (m) {
				case 1: t->app_cursor = set; break;
				case 7: t->auto_wrap = set; break;
				case 25: t->cursor_visible = set; break;
				case 47: case 1047: case 1049:
					vterm_swap_alt(t, set);
					break;
				case 1000: case 1002: t->mouse_btn = set; break;
				case 1006: t->mouse_sgr = set; break;
				case 2004: t->bracketed_paste = set; break;
				default: break;
				}
			}
		}
		return;
	}

	switch (ch) {
	case 'A': /* CUU */
		t->cy -= n1;
		if (t->cy < t->scroll_top && t->cy + n1 >= t->scroll_top)
			t->cy = t->scroll_top;
		if (t->cy < 0) t->cy = 0;
		t->wrap_pending = false;
		break;
	case 'B': /* CUD */
		t->cy += n1;
		if (t->cy > t->scroll_bot && t->cy - n1 <= t->scroll_bot)
			t->cy = t->scroll_bot;
		if (t->cy >= t->rows) t->cy = t->rows - 1;
		t->wrap_pending = false;
		break;
	case 'C': /* CUF */
		t->cx += n1;
		if (t->cx >= t->cols) t->cx = t->cols - 1;
		t->wrap_pending = false;
		break;
	case 'D': /* CUB */
		t->cx -= n1;
		if (t->cx < 0) t->cx = 0;
		t->wrap_pending = false;
		break;
	case 'E': /* CNL */
		t->cy += n1;
		if (t->cy >= t->rows) t->cy = t->rows - 1;
		t->cx = 0;
		t->wrap_pending = false;
		break;
	case 'F': /* CPL */
		t->cy -= n1;
		if (t->cy < 0) t->cy = 0;
		t->cx = 0;
		t->wrap_pending = false;
		break;
	case 'G': case '`': /* CHA */
		t->cx = n1 - 1;
		if (t->cx < 0) t->cx = 0;
		if (t->cx >= t->cols) t->cx = t->cols - 1;
		t->wrap_pending = false;
		break;
	case 'd': /* VPA */
		t->cy = n1 - 1;
		if (t->cy < 0) t->cy = 0;
		if (t->cy >= t->rows) t->cy = t->rows - 1;
		t->wrap_pending = false;
		break;
	case 'H': case 'f': { /* CUP */
		int r = (p0 > 0 ? p0 : 1) - 1;
		int c = (p1 > 0 ? p1 : 1) - 1;
		if (r < 0) r = 0;
		if (r >= t->rows) r = t->rows - 1;
		if (c < 0) c = 0;
		if (c >= t->cols) c = t->cols - 1;
		t->cy = r;
		t->cx = c;
		t->wrap_pending = false;
		break;
	}
	case 'J': { /* ED */
		struct cell b = blank_cell(t);
		if (p0 == 0) {
			for (int c = t->cx; c < t->cols; c++) {
				t->grid[t->cy * t->cols + c] = b;
				t->dirty[t->cy * t->cols + c] = 1;
			}
			for (int r = t->cy + 1; r < t->rows; r++)
				vterm_clear_row(t, r);
		} else if (p0 == 1) {
			for (int r = 0; r < t->cy; r++)
				vterm_clear_row(t, r);
			for (int c = 0; c <= t->cx; c++) {
				t->grid[t->cy * t->cols + c] = b;
				t->dirty[t->cy * t->cols + c] = 1;
			}
		} else if (p0 == 2 || p0 == 3) {
			for (int r = 0; r < t->rows; r++)
				vterm_clear_row(t, r);
			if (p0 == 3) {
				t->sb_count = 0;
				t->sb_head = 0;
				t->sb_view = 0;
			}
		}
		break;
	}
	case 'K': { /* EL */
		struct cell b = blank_cell(t);
		int c0 = (p0 == 0) ? t->cx : 0;
		int c1 = (p0 == 1) ? t->cx + 1 : t->cols;
		for (int c = c0; c < c1; c++) {
			t->grid[t->cy * t->cols + c] = b;
			t->dirty[t->cy * t->cols + c] = 1;
		}
		break;
	}
	case 'X': { /* ECH */
		struct cell b = blank_cell(t);
		for (int c = t->cx; c < t->cx + n1 && c < t->cols; c++) {
			t->grid[t->cy * t->cols + c] = b;
			t->dirty[t->cy * t->cols + c] = 1;
		}
		break;
	}
	case 'L': /* IL */
		if (t->cy >= t->scroll_top && t->cy <= t->scroll_bot)
			vterm_scroll_down(t, t->cy, t->scroll_bot, n1);
		break;
	case 'M': /* DL */
		if (t->cy >= t->scroll_top && t->cy <= t->scroll_bot)
			vterm_scroll_up(t, t->cy, t->scroll_bot, n1);
		break;
	case 'S': /* SU */
		vterm_scroll_up(t, t->scroll_top, t->scroll_bot, n1);
		break;
	case 'T': /* SD */
		vterm_scroll_down(t, t->scroll_top, t->scroll_bot, n1);
		break;
	case '@': { /* ICH */
		struct cell b = blank_cell(t);
		struct cell *row = t->grid + t->cy * t->cols;
		int rem = t->cols - t->cx;
		int cnt = n1 < rem ? n1 : rem;
		if (rem - cnt > 0)
			memmove(row + t->cx + cnt, row + t->cx,
				(size_t)(rem - cnt) * sizeof(struct cell));
		for (int c = t->cx; c < t->cx + cnt; c++)
			row[c] = b;
		memset(t->dirty + t->cy * t->cols + t->cx, 1, (size_t)rem);
		break;
	}
	case 'P': { /* DCH */
		struct cell b = blank_cell(t);
		struct cell *row = t->grid + t->cy * t->cols;
		int rem = t->cols - t->cx;
		int cnt = n1 < rem ? n1 : rem;
		if (rem - cnt > 0)
			memmove(row + t->cx, row + t->cx + cnt,
				(size_t)(rem - cnt) * sizeof(struct cell));
		for (int c = t->cols - cnt; c < t->cols; c++)
			row[c] = b;
		memset(t->dirty + t->cy * t->cols + t->cx, 1, (size_t)rem);
		break;
	}
	case 'm':
		vterm_handle_sgr(t);
		break;
	case 'r': { /* DECSTBM */
		int top = (p0 > 0 ? p0 : 1) - 1;
		int bot = (p1 > 0 ? p1 : t->rows) - 1;
		if (top < 0) top = 0;
		if (bot >= t->rows) bot = t->rows - 1;
		if (top < bot) {
			t->scroll_top = top;
			t->scroll_bot = bot;
		} else {
			t->scroll_top = 0;
			t->scroll_bot = t->rows - 1;
		}
		t->cx = 0;
		t->cy = 0;
		t->wrap_pending = false;
		break;
	}
	case 's':
		t->saved_cx = t->cx;
		t->saved_cy = t->cy;
		break;
	case 'u':
		t->cx = t->saved_cx;
		t->cy = t->saved_cy;
		if (t->cx >= t->cols) t->cx = t->cols - 1;
		if (t->cy >= t->rows) t->cy = t->rows - 1;
		t->wrap_pending = false;
		break;
	case 'n': /* DSR */
		if (p0 == 6) {
			char resp[32];
			int l = snprintf(resp, sizeof(resp), "\x1b[%d;%dR",
					 t->cy + 1, t->cx + 1);
			vterm_write_pty(t, resp, (size_t)l);
		} else if (p0 == 5) {
			vterm_write_pty(t, "\x1b[0n", 4);
		}
		break;
	case 'c': /* DA1 */
		if (p0 == 0)
			vterm_write_pty(t, "\x1b[?62;c", 7);
		break;
	default:
		break;
	}
}

static bool g_bell_flash = false;
static uint64_t g_bell_until_ms = 0;

static void vterm_feed(struct vterm *t, const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		uint8_t b = buf[i];

		if (t->pstate == PS_OSC) {
			if (b == 0x07) {
				t->osc_buf[t->osc_len] = '\0';
				if ((t->osc_buf[0] == '0' || t->osc_buf[0] == '2') &&
				    t->osc_buf[1] == ';') {
					snprintf(t->title, sizeof(t->title), "%s", t->osc_buf + 2);
				}
				t->pstate = PS_NORMAL;
			} else if (b == 0x1b) {
				t->pstate = PS_OSC_ESC;
			} else if (t->osc_len < (int)sizeof(t->osc_buf) - 1) {
				t->osc_buf[t->osc_len++] = (char)b;
			}
			continue;
		}
		if (t->pstate == PS_OSC_ESC) {
			if (b == '\\') {
				t->osc_buf[t->osc_len] = '\0';
				if ((t->osc_buf[0] == '0' || t->osc_buf[0] == '2') &&
				    t->osc_buf[1] == ';') {
					snprintf(t->title, sizeof(t->title), "%s", t->osc_buf + 2);
				}
			}
			t->pstate = PS_NORMAL;
			continue;
		}
		if (t->pstate == PS_ESC_CHARSET) {
			t->dec_gfx = (b == '0');
			t->pstate = PS_NORMAL;
			continue;
		}
		if (t->pstate == PS_ESC) {
			if (b == '[') {
				t->pstate = PS_CSI;
				t->csi_nparam = 0;
				t->csi_priv = false;
				memset(t->csi_params, 0, sizeof(t->csi_params));
			} else if (b == ']') {
				t->pstate = PS_OSC;
				t->osc_len = 0;
			} else if (b == '(' || b == ')' || b == '*' || b == '+') {
				t->pstate = PS_ESC_CHARSET;
			} else {
				switch (b) {
				case '7': t->saved_cx = t->cx; t->saved_cy = t->cy; break;
				case '8':
					t->cx = t->saved_cx; t->cy = t->saved_cy;
					if (t->cx >= t->cols) t->cx = t->cols - 1;
					if (t->cy >= t->rows) t->cy = t->rows - 1;
					t->wrap_pending = false;
					break;
				case 'D': /* IND */
					if (t->cy == t->scroll_bot)
						vterm_scroll_up(t, t->scroll_top, t->scroll_bot, 1);
					else if (t->cy < t->rows - 1)
						t->cy++;
					break;
				case 'M': /* RI */
					if (t->cy == t->scroll_top)
						vterm_scroll_down(t, t->scroll_top, t->scroll_bot, 1);
					else if (t->cy > 0)
						t->cy--;
					break;
				case 'E': /* NEL */
					t->cx = 0;
					t->wrap_pending = false;
					if (t->cy == t->scroll_bot)
						vterm_scroll_up(t, t->scroll_top, t->scroll_bot, 1);
					else if (t->cy < t->rows - 1)
						t->cy++;
					break;
				case 'c': /* RIS */
					t->fg = col_default_fg;
					t->bg = col_default_bg;
					t->attr = 0;
					t->scroll_top = 0;
					t->scroll_bot = t->rows - 1;
					t->cx = 0; t->cy = 0;
					t->wrap_pending = false;
					t->dec_gfx = false;
					for (int r = 0; r < t->rows; r++)
						vterm_clear_row(t, r);
					break;
				default:
					break;
				}
				t->pstate = PS_NORMAL;
			}
			continue;
		}
		if (t->pstate == PS_CSI) {
			if (b == '?' || b == '>' || b == '=' || b == '!') {
				if (t->csi_nparam == 0)
					t->csi_priv = (b == '?');
			} else if (b >= '0' && b <= '9') {
				if (t->csi_nparam == 0)
					t->csi_nparam = 1;
				if (t->csi_nparam <= 16)
					t->csi_params[t->csi_nparam - 1] =
						t->csi_params[t->csi_nparam - 1] * 10 + (b - '0');
			} else if (b == ';' || b == ':') {
				if (t->csi_nparam == 0)
					t->csi_nparam = 1;
				if (t->csi_nparam < 16)
					t->csi_nparam++;
			} else if (b >= 0x20 && b <= 0x2f) {
				/* Intermediate byte, ignore */
			} else if (b >= 0x40 && b <= 0x7e) {
				vterm_handle_csi(t, (char)b);
				t->pstate = PS_NORMAL;
			} else {
				t->pstate = PS_NORMAL;
			}
			continue;
		}

		/* PS_NORMAL: control characters */
		if (b < 0x20 || b == 0x7f) {
			t->utf8_rem = 0;
			switch (b) {
			case 0x07: /* BEL */
				g_bell_flash = true;
				g_bell_until_ms = now_ms() + 180;
				break;
			case 0x08: /* BS */
				if (t->wrap_pending)
					t->wrap_pending = false;
				else if (t->cx > 0)
					t->cx--;
				break;
			case 0x09: /* HT */
				t->wrap_pending = false;
				t->cx = (t->cx + 8) & ~7;
				if (t->cx >= t->cols)
					t->cx = t->cols - 1;
				break;
			case 0x0a: case 0x0b: case 0x0c: /* LF/VT/FF */
				t->wrap_pending = false;
				if (t->cy == t->scroll_bot)
					vterm_scroll_up(t, t->scroll_top, t->scroll_bot, 1);
				else if (t->cy < t->rows - 1)
					t->cy++;
				break;
			case 0x0d: /* CR */
				t->cx = 0;
				t->wrap_pending = false;
				break;
			case 0x0e: t->dec_gfx = true; break;
			case 0x0f: t->dec_gfx = false; break;
			case 0x1b: t->pstate = PS_ESC; break;
			default: break;
			}
			continue;
		}

		/* UTF-8 decoding */
		if (t->utf8_rem > 0) {
			if ((b & 0xc0) == 0x80) {
				t->utf8_cp = (t->utf8_cp << 6) | (b & 0x3f);
				if (--t->utf8_rem == 0)
					vterm_put_cp(t, t->utf8_cp);
			} else {
				t->utf8_rem = 0;
				vterm_put_cp(t, b);
			}
		} else if (b < 0x80) {
			vterm_put_cp(t, b);
		} else if ((b & 0xe0) == 0xc0) {
			t->utf8_cp = b & 0x1f;
			t->utf8_rem = 1;
		} else if ((b & 0xf0) == 0xe0) {
			t->utf8_cp = b & 0x0f;
			t->utf8_rem = 2;
		} else if ((b & 0xf8) == 0xf0) {
			t->utf8_cp = b & 0x07;
			t->utf8_rem = 3;
		}
	}
}

/* ============================================================================
 * Rhodium Hardware Input: AZERTY/QWERTY Keyboard + LEDs + Zoom Bar + Touch
 * ============================================================================ */

static bool g_swap_qwerty = false; /* Kernel htc-microp-ksc already emits native FR AZERTY keycodes; true swaps A<->Q, Z<->W */
static bool g_shift_held = false;
static int  g_shift_sticky = 0; /* 0=off, 1=one-shot, 2=caps-lock */
static bool g_fn_held = false;
static int  g_fn_sticky = 0;    /* 0=off, 1=one-shot, 2=fn-lock */
static bool g_ctrl_held = false;
static bool g_ctrl_sticky = false;
static bool g_alt_sticky = false;
static bool g_help_overlay = false;
static bool g_status_dirty = true;
static uint64_t g_last_shift_tap_ms = 0;
static uint64_t g_last_fn_tap_ms = 0;
static bool g_shift_used = false;
static bool g_fn_used = false;
static bool g_ctrl_used = false;
static int  g_backlight = 8;
static uint64_t g_bl_toast_until_ms = 0;
static int  g_zoom_bl_acc = 0;
static bool g_zoom_bl_active = false;

static void sync_hw_leds(void)
{
	write_sysfs_str("/sys/class/leds/rhodium::caps/brightness",
			(g_shift_sticky == 2) ? "1\n" : "0\n");
	write_sysfs_str("/sys/class/leds/rhodium::fn/brightness",
			(g_fn_sticky == 2 || g_fn_held) ? "1\n" : "0\n");
}

static void set_backlight(int lvl)
{
	if (lvl < 1) lvl = 1;
	if (lvl > 10) lvl = 10;
	g_backlight = lvl;
	g_bl_toast_until_ms = now_ms() + 1500;
	char buf[8];
	snprintf(buf, sizeof(buf), "%d\n", lvl);
	write_sysfs_str("/sys/class/backlight/rhodium-backlight/brightness", buf);
	g_status_dirty = true;
}

static void relayout_all(void)
{
	const struct rhodium_font *f = &rhodium_fonts[g_font_idx];
	int cols = screen_w() / f->w;
	int rows = (screen_h() - STATUS_H) / f->h;

	fill_rect(0, 0, screen_w(), screen_h(), col_default_bg);
	for (int i = 0; i < MAX_TABS; i++) {
		if (g_tabs[i].active)
			vterm_resize(&g_tabs[i], cols, rows);
	}
	g_status_dirty = true;
}

static void switch_tab(int idx)
{
	if (idx < 0 || idx >= MAX_TABS)
		return;
	if (!g_tabs[idx].active) {
		const struct rhodium_font *f = &rhodium_fonts[g_font_idx];
		int cols = screen_w() / f->w;
		int rows = (screen_h() - STATUS_H) / f->h;
		vterm_spawn(&g_tabs[idx], cols, rows, NULL);
	}
	g_cur_tab = idx;
	g_tabs[idx].full_redraw = true;
	g_status_dirty = true;
}

static void handle_slide(int open)
{
	g_rot = open ? ROT_LAND_CCW : ROT_PORTRAIT;
	write_sysfs_str("/sys/class/leds/rhodium::kbd_backlight/brightness",
			open ? "1\n" : "0\n");
	relayout_all();
}

/*
 * Authentic HTC Touch Pro2 French (eT9.Rhodium.040C.kmap.txt) Fn layer:
 *   - All printed 040C legends match verbatim (1..0, U..P, H..L, N/M, accents).
 *   - Unprinted Fn keys (T, Y, Q, G, W, X, C, V, B, ',') carry shell symbols
 *     (~ ` | \ [ ] { } < >) so every ASCII symbol is 1-chord reachable.
 */
static const char *map_fn_str(uint16_t code)
{
	switch (code) {
	/* Row 1 (printed) */
	case KEY_1: return "!";
	case KEY_2: return "@";
	case KEY_3: return "#";
	case KEY_4: return "$";
	case KEY_5: return "%";
	case KEY_6: return "^";
	case KEY_7: return "&";
	case KEY_8: return "*";
	case KEY_9: return "(";
	case KEY_0: return ")";

	/* Row 2: A Z E R (printed accents), T Y (shell), U I O P (printed) */
	case KEY_A: return "\xc3\xa0"; /* à */
	case KEY_Z: return "\xc3\xa8"; /* è */
	case KEY_E: return "\xe2\x82\xac"; /* € */
	case KEY_R: return "\xc3\xa9"; /* é */
	case KEY_T: return "~";
	case KEY_Y: return "`";
	case KEY_U: return "+";
	case KEY_I: return "=";
	case KEY_O: return "-";
	case KEY_P: return "_";

	/* Row 3: Q (shell), S D F (printed accents), G (shell), H J K L (printed) */
	case KEY_Q: return "|";
	case KEY_S: return "\xc3\xaa"; /* ê */
	case KEY_D: return "\xc3\xb4"; /* ô */
	case KEY_F: return "\xc3\xb9"; /* ù */
	case KEY_G: return "\\";
	case KEY_H: return ";";
	case KEY_J: return ":";
	case KEY_K: return "'";
	case KEY_L: return "\"";

	/* Row 4: W X C V B (shell), N M (printed) */
	case KEY_W: return "[";
	case KEY_X: return "]";
	case KEY_C: return "{";
	case KEY_V: return "}";
	case KEY_B: return "<";
	case KEY_N: return "/";
	case KEY_M: return "?";

	/* Row 5 */
	case KEY_COMMA: return ">";
	case KEY_DOT:   return ":";
	case KEY_MAIL:  return "|";
	case KEY_SPACE: return "\t";
	default: return NULL;
	}
}

static char map_base_char(uint16_t code, bool swap_qwerty)
{
	switch (code) {
	case KEY_1: return '1';
	case KEY_2: return '2';
	case KEY_3: return '3';
	case KEY_4: return '4';
	case KEY_5: return '5';
	case KEY_6: return '6';
	case KEY_7: return '7';
	case KEY_8: return '8';
	case KEY_9: return '9';
	case KEY_0: return '0';
	case KEY_A: return swap_qwerty ? 'q' : 'a';
	case KEY_Z: return swap_qwerty ? 'w' : 'z';
	case KEY_E: return 'e';
	case KEY_R: return 'r';
	case KEY_T: return 't';
	case KEY_Y: return 'y';
	case KEY_U: return 'u';
	case KEY_I: return 'i';
	case KEY_O: return 'o';
	case KEY_P: return 'p';
	case KEY_Q: return swap_qwerty ? 'a' : 'q';
	case KEY_S: return 's';
	case KEY_D: return 'd';
	case KEY_F: return 'f';
	case KEY_G: return 'g';
	case KEY_H: return 'h';
	case KEY_J: return 'j';
	case KEY_K: return 'k';
	case KEY_L: return 'l';
	case KEY_W: return swap_qwerty ? 'z' : 'w';
	case KEY_X: return 'x';
	case KEY_C: return 'c';
	case KEY_V: return 'v';
	case KEY_B: return 'b';
	case KEY_N: return 'n';
	case KEY_M: return 'm';
	case KEY_COMMA: return ',';
	case KEY_DOT:   return '.';
	case KEY_SPACE: return ' ';
	default: return 0;
	}
}

static void handle_key_event(uint16_t code, int value)
{
	struct vterm *t = &g_tabs[g_cur_tab];
	uint64_t now = now_ms();

	/* Modifier keys */
	if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
		if (value == 1) {
			g_shift_held = true;
			g_shift_used = false;
		} else if (value == 0) {
			g_shift_held = false;
			if (!g_shift_used) {
				if (g_shift_sticky == 2) {
					g_shift_sticky = 0;
				} else if (now - g_last_shift_tap_ms < 450 && g_shift_sticky == 1) {
					g_shift_sticky = 2;
				} else {
					g_shift_sticky = (g_shift_sticky == 0) ? 1 : 0;
				}
				g_last_shift_tap_ms = now;
			}
			sync_hw_leds();
			g_status_dirty = true;
		}
		return;
	}
	if (code == KEY_LEFTALT || code == KEY_RIGHTALT) { /* Physical FN key */
		if (value == 1) {
			g_fn_held = true;
			g_fn_used = false;
			sync_hw_leds();
		} else if (value == 0) {
			g_fn_held = false;
			if (!g_fn_used) {
				if (g_fn_sticky == 2) {
					g_fn_sticky = 0;
				} else if (now - g_last_fn_tap_ms < 450 && g_fn_sticky == 1) {
					g_fn_sticky = 2;
				} else {
					g_fn_sticky = (g_fn_sticky == 0) ? 1 : 0;
				}
				g_last_fn_tap_ms = now;
			}
			sync_hw_leds();
			g_status_dirty = true;
		}
		return;
	}
	if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL) {
		if (value == 1) {
			g_ctrl_held = true;
			g_ctrl_used = false;
			g_status_dirty = true;
		} else if (value == 0) {
			g_ctrl_held = false;
			if (!g_ctrl_used)
				g_ctrl_sticky = !g_ctrl_sticky;
			g_status_dirty = true;
		}
		return;
	}

	if (value == 0) /* Ignore non-modifier key release */
		return;

	if (g_help_overlay) {
		g_help_overlay = false;
		t->full_redraw = true;
		g_status_dirty = true;
		return;
	}

	bool shift = g_shift_held || (g_shift_sticky > 0);
	bool fn    = g_fn_held    || (g_fn_sticky > 0);
	bool ctrl  = g_ctrl_held  || g_ctrl_sticky;
	if (g_shift_held) g_shift_used = true;
	if (g_fn_held)    g_fn_used = true;
	if (g_ctrl_held)  g_ctrl_used = true;

	/* Terminal control hotkeys: Ctrl+Fn+<key> */
	if (ctrl && fn) {
		bool handled = true;
		switch (code) {
		case KEY_1: switch_tab(0); break;
		case KEY_2: switch_tab(1); break;
		case KEY_3: switch_tab(2); break;
		case KEY_4: switch_tab(3); break;
		case KEY_LEFT:  switch_tab((g_cur_tab + MAX_TABS - 1) % MAX_TABS); break;
		case KEY_RIGHT: switch_tab((g_cur_tab + 1) % MAX_TABS); break;
		case KEY_R:
			g_rot = (g_rot == ROT_LAND_CCW) ? ROT_LAND_CW :
				(g_rot == ROT_LAND_CW)  ? ROT_PORTRAIT : ROT_LAND_CCW;
			relayout_all();
			break;
		case KEY_L:
			g_swap_qwerty = !g_swap_qwerty;
			g_status_dirty = true;
			break;
		case KEY_F:
			g_font_idx = (g_font_idx + 1) % NUM_RHODIUM_FONTS;
			relayout_all();
			break;
		case KEY_H:
			g_help_overlay = true;
			g_status_dirty = true;
			break;
		case KEY_UP:
			set_backlight(g_backlight + 1);
			break;
		case KEY_DOWN:
			set_backlight(g_backlight - 1);
			break;
		case KEY_A: /* Toggle Meta/Alt one-shot (for screen/readline Alt+keys) */
			g_alt_sticky = !g_alt_sticky;
			g_status_dirty = true;
			break;
		default:
			handled = false;
			break;
		}
		if (handled) {
			if (g_fn_sticky == 1) g_fn_sticky = 0;
			g_ctrl_sticky = false;
			sync_hw_leds();
			g_status_dirty = true;
			return;
		}
	}

	/* Hardware convenience keys */
	if (code == KEY_SEND) {
		if (fn) {
			g_swap_qwerty = !g_swap_qwerty;
			g_status_dirty = true;
		} else {
			g_font_idx = (g_font_idx + 1) % NUM_RHODIUM_FONTS;
			relayout_all();
		}
		if (g_fn_sticky == 1) g_fn_sticky = 0;
		sync_hw_leds();
		return;
	}
	if (code == KEY_HOME || code == KEY_HOMEPAGE) {
		if (fn) {
			g_rot = (g_rot == ROT_LAND_CCW) ? ROT_LAND_CW :
				(g_rot == ROT_LAND_CW)  ? ROT_PORTRAIT : ROT_LAND_CCW;
			relayout_all();
		} else {
			g_ctrl_sticky = !g_ctrl_sticky;
			g_status_dirty = true;
		}
		if (g_fn_sticky == 1) g_fn_sticky = 0;
		sync_hw_leds();
		return;
	}

	/* Special keys -> escape sequences */
	const char *seq = NULL;
	char out[8];
	size_t out_len = 0;

	switch (code) {
	case KEY_BACK:
	case KEY_ESC:
		seq = "\x1b";
		break;
	case KEY_OK:
	case KEY_ENTER:
		seq = "\r";
		break;
	case KEY_BACKSPACE:
		seq = fn ? "\x1b[3~" : "\x7f"; /* Fn+BS = Delete */
		break;
	case KEY_MAIL:
	case KEY_TAB:
		if (fn) seq = "|";
		else if (shift) seq = "\x1b[Z";
		else seq = "\t";
		break;
	case KEY_UP:
		if (fn) {
			if (!t->alt_screen) {
				t->sb_view += t->rows / 2;
				if (t->sb_view > t->sb_count) t->sb_view = t->sb_count;
				t->full_redraw = true;
				g_status_dirty = true;
				goto done_mods;
			}
			seq = "\x1b[5~";
		} else {
			seq = t->app_cursor ? "\x1bOA" : "\x1b[A";
		}
		break;
	case KEY_DOWN:
		if (fn) {
			if (!t->alt_screen && t->sb_view > 0) {
				t->sb_view -= t->rows / 2;
				if (t->sb_view < 0) t->sb_view = 0;
				t->full_redraw = true;
				g_status_dirty = true;
				goto done_mods;
			}
			seq = "\x1b[6~";
		} else {
			seq = t->app_cursor ? "\x1bOB" : "\x1b[B";
		}
		break;
	case KEY_RIGHT:
		seq = fn ? "\x1b[F" : (t->app_cursor ? "\x1bOC" : "\x1b[C");
		break;
	case KEY_LEFT:
		seq = fn ? "\x1b[H" : (t->app_cursor ? "\x1bOD" : "\x1b[D");
		break;
	default: {
		if (fn) {
			const char *fs = map_fn_str(code);
			if (fs) {
				if (ctrl && strlen(fs) == 1) {
					char c = fs[0];
					if (c == '[') c = 0x1b;
					else if (c == '\\') c = 0x1c;
					else if (c == ']') c = 0x1d;
					else if (c == '^') c = 0x1e;
					else if (c == '_') c = 0x1f;
					else if (c == '@') c = 0;
					out[out_len++] = c;
				} else {
					seq = fs;
				}
			}
		} else {
			char c = map_base_char(code, g_swap_qwerty);
			if (c && shift) {
				if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
				else if (c == ',') c = ';';
				else if (c == '.') c = ':';
				else if (c == '1') c = '!';
				else if (c == '2') c = '@';
				else if (c == '3') c = '#';
				else if (c == '4') c = '$';
				else if (c == '5') c = '%';
				else if (c == '6') c = '^';
				else if (c == '7') c = '&';
				else if (c == '8') c = '*';
				else if (c == '9') c = '(';
				else if (c == '0') c = ')';
			}
			if (c) {
				if (ctrl) {
					if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
					else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 1);
					else if (c == ' ' || c == '@') c = 0;
					else if (c == '[') c = 0x1b;
					else if (c == '\\') c = 0x1c;
					else if (c == ']') c = 0x1d;
					else if (c == '^') c = 0x1e;
					else if (c == '_') c = 0x1f;
				}
				if (g_alt_sticky) {
					out[out_len++] = '\x1b';
					g_alt_sticky = false;
				}
				out[out_len++] = c;
			}
		}
		break;
	}
	}

	if (seq) {
		if (g_alt_sticky && seq[0] != '\x1b') {
			vterm_write_pty(t, "\x1b", 1);
			g_alt_sticky = false;
		}
		vterm_write_pty(t, seq, strlen(seq));
	} else if (out_len) {
		vterm_write_pty(t, out, out_len);
	}

done_mods:
	if (g_shift_sticky == 1) { g_shift_sticky = 0; g_status_dirty = true; }
	if (g_fn_sticky == 1)    { g_fn_sticky = 0;    g_status_dirty = true; }
	if (g_ctrl_sticky)       { g_ctrl_sticky = false; g_status_dirty = true; }
	sync_hw_leds();
}

/* ============================================================================
 * Status Bar, Touch Controls & Help Overlay
 * ============================================================================ */

struct touch_btn {
	int x1, x2;
	int id;
};
enum {
	BTN_TAB0 = 1, BTN_TAB1, BTN_TAB2, BTN_TAB3,
	BTN_LAYOUT, BTN_CTRL, BTN_ESC, BTN_TABKEY, BTN_FONT, BTN_ROT, BTN_HELP,
};
static struct touch_btn g_btns[16];
static int g_nbtns = 0;

static char g_cached_ip[24] = "no-wifi";
static int  g_cached_batt = -1;
static int  g_cached_ma = 0;
static int  g_cached_mhz = 0;
static int  g_cached_min = -1;
static uint64_t g_last_sysinfo_ms = 0;

static void refresh_sysinfo(void)
{
	uint64_t now = now_ms();
	if (now - g_last_sysinfo_ms < 2000)
		return;
	g_last_sysinfo_ms = now;

	int batt = read_sysfs_int("/sys/class/power_supply/battery/capacity", 0);
	int ma   = read_sysfs_int("/sys/class/power_supply/battery/current_now", 0) / 1000;
	int mhz  = read_sysfs_int("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", 0) / 1000;

	char ip[24];
	snprintf(ip, sizeof(ip), "offline");
	struct ifaddrs *ifa = NULL;
	if (getifaddrs(&ifa) == 0) {
		for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
			if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET)
				continue;
			if (strcmp(p->ifa_name, "wlan0") == 0 || strcmp(p->ifa_name, "ppp0") == 0) {
				struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
				inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
				break;
			}
		}
		freeifaddrs(ifa);
	}

	time_t now_t = time(NULL);
	struct tm tm_now;
	localtime_r(&now_t, &tm_now);

	if (batt != g_cached_batt || abs(ma - g_cached_ma) >= 10 ||
	    mhz != g_cached_mhz || tm_now.tm_min != g_cached_min ||
	    strcmp(ip, g_cached_ip) != 0) {
		g_cached_batt = batt;
		g_cached_ma = ma;
		g_cached_mhz = mhz;
		g_cached_min = tm_now.tm_min;
		snprintf(g_cached_ip, sizeof(g_cached_ip), "%s", ip);
		g_status_dirty = true;
	}
}

static int draw_pill(int x, const char *label, uint16_t fg, uint16_t bg, int btn_id)
{
	const struct rhodium_font *f = &rhodium_fonts[1]; /* 7x14 crisp bar font */
	int tw = (int)strlen(label) * f->w;
	int pw = tw + 8;
	if (x + pw > screen_w())
		return x;
	fill_rect(x, 2, pw, STATUS_H - 4, bg);
	draw_text_fixed(x + 4, (STATUS_H - f->h) / 2, f, label, fg, bg, true);
	if (btn_id && g_nbtns < 16) {
		g_btns[g_nbtns].x1 = x;
		g_btns[g_nbtns].x2 = x + pw;
		g_btns[g_nbtns].id = btn_id;
		g_nbtns++;
	}
	return x + pw + 3;
}

static void render_status_bar(void)
{
	struct vterm *t = &g_tabs[g_cur_tab];
	const struct rhodium_font *f = &rhodium_fonts[1]; /* 7x14 */
	int sw = screen_w();
	uint16_t bg = (g_bell_flash && now_ms() < g_bell_until_ms) ? col_bar_warn : col_bar_bg;

	fill_rect(0, 0, sw, STATUS_H, bg);
	fill_rect(0, STATUS_H - 1, sw, 1, col_bar_active);
	g_nbtns = 0;

	int x = 3;
	/* Tabs 1..4 */
	for (int i = 0; i < MAX_TABS; i++) {
		char lbl[4] = { (char)('1' + i), '\0' };
		uint16_t pbg = (i == g_cur_tab) ? col_bar_accent :
			       (g_tabs[i].active ? col_bar_active : bg);
		uint16_t pfg = (i == g_cur_tab) ? col_cursor_fg :
			       (g_tabs[i].active ? col_bar_fg : col_bar_dim);
		x = draw_pill(x, lbl, pfg, pbg, BTN_TAB0 + i);
	}

	/* Quick touch / modifier pills */
	x = draw_pill(x, g_swap_qwerty ? "SWP" : "FR", col_bar_fg, col_bar_active, BTN_LAYOUT);
	x = draw_pill(x, "CTL", (g_ctrl_held || g_ctrl_sticky) ? col_cursor_fg : col_bar_fg,
		      (g_ctrl_held || g_ctrl_sticky) ? col_bar_warn : col_bar_active, BTN_CTRL);
	x = draw_pill(x, "ESC", col_bar_fg, col_bar_active, BTN_ESC);
	x = draw_pill(x, "TAB", col_bar_fg, col_bar_active, BTN_TABKEY);
	x = draw_pill(x, rhodium_fonts[g_font_idx].name, col_bar_fg, col_bar_active, BTN_FONT);
	x = draw_pill(x, g_rot == ROT_PORTRAIT ? "P" : "L", col_bar_fg, col_bar_active, BTN_ROT);
	x = draw_pill(x, "?", g_help_overlay ? col_cursor_fg : col_bar_fg,
		      g_help_overlay ? col_bar_accent : col_bar_active, BTN_HELP);

	if (g_fn_held || g_fn_sticky)
		x = draw_pill(x, g_fn_sticky == 2 ? "FNL" : "FN", col_cursor_fg, palette_256[3], 0);
	if (g_shift_sticky == 2)
		x = draw_pill(x, "CAP", col_cursor_fg, palette_256[2], 0);
	if (g_alt_sticky)
		x = draw_pill(x, "ALT", col_cursor_fg, palette_256[5], 0);
	if (g_bl_toast_until_ms && now_ms() < g_bl_toast_until_ms) {
		char bls[12];
		snprintf(bls, sizeof(bls), "BL:%d", g_backlight);
		x = draw_pill(x, bls, col_cursor_fg, palette_256[6], 0);
	}

	/* Right-aligned system telemetry */
	time_t now_t = time(NULL);
	struct tm tm_now;
	localtime_r(&now_t, &tm_now);
	char right[96];
	if (sw >= 700) {
		snprintf(right, sizeof(right), "%s %dMHz %dHz %d%%%+dmA %02d:%02d",
			 g_cached_ip, g_cached_mhz, g_drm.cur_hz,
			 g_cached_batt, g_cached_ma, tm_now.tm_hour, tm_now.tm_min);
	} else {
		snprintf(right, sizeof(right), "%d%% %02d:%02d",
			 g_cached_batt, tm_now.tm_hour, tm_now.tm_min);
	}
	int rw = (int)strlen(right) * f->w;
	int rx = sw - rw - 4;
	if (rx > x + 6) {
		/* Center title / scrollback indicator in remaining gap */
		char mid[64];
		if (t->sb_view > 0)
			snprintf(mid, sizeof(mid), "[SCROLL -%d]", t->sb_view);
		else
			snprintf(mid, sizeof(mid), "%s", t->title);
		int max_chars = (rx - x - 6) / f->w;
		if (max_chars > 2) {
			if ((int)strlen(mid) > max_chars)
				mid[max_chars] = '\0';
			draw_text_fixed(x + 2, (STATUS_H - f->h) / 2, f, mid,
					t->sb_view > 0 ? palette_256[3] : col_bar_dim, bg, false);
		}
		draw_text_fixed(rx, (STATUS_H - f->h) / 2, f, right, col_bar_fg, bg, false);
	}
	g_status_dirty = false;
}

static void render_help_overlay(void)
{
	const struct rhodium_font *f = &rhodium_fonts[1]; /* 7x14 */
	int sw = screen_w(), sh = screen_h();
	int bw = sw - 40, bh = sh - STATUS_H - 36;
	int bx = 20, by = STATUS_H + 18;
	uint16_t bg = rgb565(28, 32, 48);
	uint16_t bd = col_bar_accent;

	fill_rect(bx, by, bw, bh, bg);
	fill_rect(bx, by, bw, 2, bd);
	fill_rect(bx, by + bh - 2, bw, 2, bd);
	fill_rect(bx, by, 2, bh, bd);
	fill_rect(bx + bw - 2, by, 2, bh, bd);

	static const char *lines[] = {
		"rhodium-term  (MDP 3.0.7 Partial Damage + 60/80Hz QMS)",
		"",
		"HARDWARE KEYS:",
		"  BACK = ESC    MAIL = TAB (Fn+|)    OK = ENTER",
		"  HOME = sticky CTRL (Fn+HOME = Rotate)  SEND = Font (Fn+SEND = AZ/QW)",
		"  SHIFT/FN: tap=sticky, 2x tap=Lock (Caps/Fn LEDs)",
		"  ZOOM BAR: scrollback (alt-screen: PgUp/PgDn) | Fn+Zoom = Backlight",
		"",
		"HOTKEYS (Ctrl + Fn + key):",
		"  1..4 or Left/Right = Switch/spawn tab   F = Font   R = Rotate   L = FR/SWP",
		"  Up/Dn = Backlight +/-     A = Meta/Alt    H = This help",
		"",
		"FN SYMBOL MAP (HTC Touch Pro2 040C FR + shell extras):",
		"  1..0 : ! @ # $ % ^ & * ( )      (numbers direct, Shift = symbols)",
		"  A..P : a` e` EUR e' ~ ` + = - _   (U=+ I== O=- P=_  T=~ Y=`)",
		"  Q..L : | e^ o^ u` \\ ; : ' \"      (H=; J=: K=' L=\"  Q=| G=\\)",
		"  W..M : [ ] { } < / ?             (N=/ M=?  Fn+,=> Fn+BS=Del)",
		"",
		"Press any key or tap screen to close.",
	};
	int y = by + 10;
	for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
		if (y + f->h > by + bh - 6)
			break;
		uint16_t col = (i == 0 || lines[i][0] != ' ') ? col_bar_accent : col_bar_fg;
		draw_text_fixed(bx + 12, y, f, lines[i], col, bg, i == 0);
		y += f->h + 2;
	}
}

static void render_terminal(void)
{
	struct vterm *t = &g_tabs[g_cur_tab];
	const struct rhodium_font *f = &rhodium_fonts[g_font_idx];
	int cw = f->w, ch = f->h;

	if (g_help_overlay) {
		if (g_status_dirty) {
			render_status_bar();
			render_help_overlay();
		}
		drm_flush(&g_drm);
		return;
	}

	if (g_status_dirty)
		render_status_bar();

	/* Erase previous cursor cell if cursor moved or hid */
	if (t->prev_cursor_drawn &&
	    (t->prev_cx != t->cx || t->prev_cy != t->cy || !t->cursor_visible || t->sb_view > 0)) {
		if (t->prev_cy < t->rows && t->prev_cx < t->cols)
			t->dirty[t->prev_cy * t->cols + t->prev_cx] = 1;
		t->prev_cursor_drawn = false;
	}

	bool show_cursor = t->cursor_visible && (t->sb_view == 0);
	if (show_cursor && t->cy < t->rows && t->cx < t->cols &&
	    (!t->prev_cursor_drawn || t->prev_cx != t->cx || t->prev_cy != t->cy))
		t->dirty[t->cy * t->cols + t->cx] = 1;

	if (t->full_redraw) {
		/* Clear right/bottom remainder margins */
		int used_w = t->cols * cw;
		int used_h = t->rows * ch;
		if (used_w < screen_w())
			fill_rect(used_w, STATUS_H, screen_w() - used_w, screen_h() - STATUS_H, col_default_bg);
		if (STATUS_H + used_h < screen_h())
			fill_rect(0, STATUS_H + used_h, screen_w(), screen_h() - (STATUS_H + used_h), col_default_bg);
		memset(t->dirty, 1, (size_t)t->cols * t->rows);
		t->full_redraw = false;
	}

	for (int r = 0; r < t->rows; r++) {
		int ly = STATUS_H + r * ch;
		const struct cell *row_src = NULL;
		if (t->sb_view > 0) {
			int sb_row = t->sb_view - r;
			if (sb_row > 0 && sb_row <= t->sb_count) {
				int idx = (t->sb_head - sb_row + SCROLLBACK_LINES) % SCROLLBACK_LINES;
				row_src = t->sb + idx * MAX_COLS;
			} else {
				int gr = r - t->sb_view;
				if (gr >= 0 && gr < t->rows)
					row_src = t->grid + gr * t->cols;
			}
		} else {
			row_src = t->grid + r * t->cols;
		}

		for (int c = 0; c < t->cols; c++) {
			int didx = r * t->cols + c;
			if (!t->dirty[didx])
				continue;
			t->dirty[didx] = 0;

			struct cell cell = row_src ? row_src[c] : blank_cell(NULL);
			uint32_t cp = cell.cp_attr & CP_MASK;
			uint16_t fg = cell.fg;
			uint16_t bg = cell.bg;
			bool bold = (cell.cp_attr & ATTR_BOLD) != 0;
			bool ul   = (cell.cp_attr & ATTR_UNDERLINE) != 0;
			if (cell.cp_attr & ATTR_REVERSE) {
				uint16_t tmp = fg; fg = bg; bg = tmp;
			}
			if (cell.cp_attr & ATTR_CONCEAL)
				cp = ' ';
			if (show_cursor && r == t->cy && c == t->cx) {
				fg = col_cursor_fg;
				bg = col_cursor_bg;
				t->prev_cx = t->cx;
				t->prev_cy = t->cy;
				t->prev_cursor_drawn = true;
			}
			draw_glyph(c * cw, ly, f, cp, fg, bg, bold, ul);
		}
	}

	drm_flush(&g_drm);
}

/* ============================================================================
 * Input Device Discovery & Touch / Zoom Bar Handling
 * ============================================================================ */

static int open_input_by_name(const char *substr, bool grab)
{
	DIR *dir = opendir("/dev/input");
	if (!dir)
		return -1;
	struct dirent *de;
	int found = -1;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "event", 5) != 0)
			continue;
		char path[64], name[128] = { 0 };
		snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0 &&
		    strstr(name, substr) != NULL) {
			if (grab)
				ioctl(fd, EVIOCGRAB, (void *)1);
			found = fd;
			break;
		}
		close(fd);
	}
	closedir(dir);
	return found;
}

struct touch_state {
	int fd;
	int min_x, max_x, min_y, max_y;
	int raw_x, raw_y;
	bool down;
	int start_lx, start_ly;
	int last_ly;
	bool dragging;
};

static void touch_init(struct touch_state *ts)
{
	memset(ts, 0, sizeof(*ts));
	ts->fd = open_input_by_name("TSSC Touchscreen", false);
	ts->min_x = 0; ts->max_x = 900;
	ts->min_y = 0; ts->max_y = 935;
	if (ts->fd >= 0) {
		struct input_absinfo ax, ay;
		if (ioctl(ts->fd, EVIOCGABS(ABS_X), &ax) == 0 && ax.maximum > ax.minimum) {
			ts->min_x = ax.minimum;
			ts->max_x = ax.maximum;
		}
		if (ioctl(ts->fd, EVIOCGABS(ABS_Y), &ay) == 0 && ay.maximum > ay.minimum) {
			ts->min_y = ay.minimum;
			ts->max_y = ay.maximum;
		}
	}
}

static void touch_to_logical(const struct touch_state *ts, int *lx, int *ly)
{
	int px = (ts->raw_x - ts->min_x) * (PANEL_W - 1) / (ts->max_x - ts->min_x);
	int py = (ts->raw_y - ts->min_y) * (PANEL_H - 1) / (ts->max_y - ts->min_y);
	if (px < 0) px = 0;
	if (px >= PANEL_W) px = PANEL_W - 1;
	if (py < 0) py = 0;
	if (py >= PANEL_H) py = PANEL_H - 1;

	if (g_rot == ROT_LAND_CCW) {
		*lx = py;
		*ly = (PANEL_W - 1) - px;
	} else if (g_rot == ROT_LAND_CW) {
		*lx = (PANEL_H - 1) - py;
		*ly = px;
	} else {
		*lx = px;
		*ly = py;
	}
}

static void handle_touch_tap(int lx, int ly)
{
	struct vterm *t = &g_tabs[g_cur_tab];
	if (g_help_overlay) {
		g_help_overlay = false;
		t->full_redraw = true;
		g_status_dirty = true;
		return;
	}
	if (ly <= STATUS_H + 8) {
		for (int i = 0; i < g_nbtns; i++) {
			if (lx >= g_btns[i].x1 - 2 && lx <= g_btns[i].x2 + 2) {
				switch (g_btns[i].id) {
				case BTN_TAB0: switch_tab(0); break;
				case BTN_TAB1: switch_tab(1); break;
				case BTN_TAB2: switch_tab(2); break;
				case BTN_TAB3: switch_tab(3); break;
				case BTN_LAYOUT: g_swap_qwerty = !g_swap_qwerty; g_status_dirty = true; break;
				case BTN_CTRL: g_ctrl_sticky = !g_ctrl_sticky; g_status_dirty = true; break;
				case BTN_ESC: vterm_write_pty(t, "\x1b", 1); break;
				case BTN_TABKEY: vterm_write_pty(t, "\t", 1); break;
				case BTN_FONT:
					g_font_idx = (g_font_idx + 1) % NUM_RHODIUM_FONTS;
					relayout_all();
					break;
				case BTN_ROT:
					g_rot = (g_rot == ROT_LAND_CCW) ? ROT_LAND_CW :
						(g_rot == ROT_LAND_CW)  ? ROT_PORTRAIT : ROT_LAND_CCW;
					relayout_all();
					break;
				case BTN_HELP:
					g_help_overlay = !g_help_overlay;
					if (!g_help_overlay) t->full_redraw = true;
					g_status_dirty = true;
					break;
				default: break;
				}
				return;
			}
		}
		return;
	}

	/* SGR mouse click inside terminal viewport if requested by app (tmux/htop/vim) */
	if (t->mouse_btn && t->mouse_sgr) {
		const struct rhodium_font *f = &rhodium_fonts[g_font_idx];
		int col = lx / f->w + 1;
		int row = (ly - STATUS_H) / f->h + 1;
		if (col >= 1 && col <= t->cols && row >= 1 && row <= t->rows) {
			char seq[40];
			int n = snprintf(seq, sizeof(seq), "\x1b[<0;%d;%dM\x1b[<0;%d;%dm",
					 col, row, col, row);
			vterm_write_pty(t, seq, (size_t)n);
		}
	}
}

static void handle_touch_events(struct touch_state *ts)
{
	struct input_event ev;
	while (read(ts->fd, &ev, sizeof(ev)) == sizeof(ev)) {
		if (ev.type == EV_ABS) {
			if (ev.code == ABS_X) ts->raw_x = ev.value;
			else if (ev.code == ABS_Y) ts->raw_y = ev.value;
		} else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
			if (ev.value == 1) {
				ts->down = true;
				ts->dragging = false;
				touch_to_logical(ts, &ts->start_lx, &ts->start_ly);
				ts->last_ly = ts->start_ly;
			} else if (ev.value == 0 && ts->down) {
				int lx, ly;
				touch_to_logical(ts, &lx, &ly);
				if (!ts->dragging)
					handle_touch_tap(lx, ly);
				ts->down = false;
				ts->dragging = false;
			}
		} else if (ev.type == EV_SYN && ts->down) {
			int lx, ly;
			touch_to_logical(ts, &lx, &ly);
			if (ts->start_ly > STATUS_H + 8) {
				int dy = ly - ts->last_ly;
				const struct rhodium_font *f = &rhodium_fonts[g_font_idx];
				if (abs(ly - ts->start_ly) > f->h)
					ts->dragging = true;
				if (ts->dragging && abs(dy) >= f->h) {
					int lines = dy / f->h;
					ts->last_ly += lines * f->h;
					struct vterm *t = &g_tabs[g_cur_tab];
					if (!t->alt_screen) {
						t->sb_view += lines;
						if (t->sb_view < 0) t->sb_view = 0;
						if (t->sb_view > t->sb_count) t->sb_view = t->sb_count;
						t->full_redraw = true;
						g_status_dirty = true;
					} else {
						const char *s = (lines > 0) ? "\x1b[A" : "\x1b[B";
						for (int k = 0; k < abs(lines); k++)
							vterm_write_pty(t, s, 3);
					}
				}
			}
		}
	}
}

static void handle_zoom_events(int fd)
{
	struct input_event ev;
	struct vterm *t = &g_tabs[g_cur_tab];
	while (read(fd, &ev, sizeof(ev)) == sizeof(ev)) {
		if (ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 0) {
			g_zoom_bl_acc = 0;
			if (g_zoom_bl_active) {
				g_zoom_bl_active = false;
				if (g_fn_sticky == 1) {
					g_fn_sticky = 0;
					sync_hw_leds();
					g_status_dirty = true;
				}
			}
			continue;
		}
		if (ev.type == EV_REL && ev.code == REL_WHEEL && ev.value != 0) {
			if (g_fn_held || g_fn_sticky > 0) {
				if (g_fn_held)
					g_fn_used = true;
				g_zoom_bl_active = true;
				g_zoom_bl_acc += ev.value;
				if (g_zoom_bl_acc >= 2 || g_zoom_bl_acc <= -2) {
					int delta = g_zoom_bl_acc / 2;
					g_zoom_bl_acc %= 2;
					set_backlight(g_backlight + delta);
				}
			} else if (!t->alt_screen) {
				t->sb_view += ev.value * 3;
				if (t->sb_view < 0) t->sb_view = 0;
				if (t->sb_view > t->sb_count) t->sb_view = t->sb_count;
				t->full_redraw = true;
				g_status_dirty = true;
			} else if (t->mouse_btn && t->mouse_sgr) {
				int btn = (ev.value > 0) ? 64 : 65;
				char seq[32];
				int n = snprintf(seq, sizeof(seq), "\x1b[<%d;1;1M", btn);
				vterm_write_pty(t, seq, (size_t)n);
			} else {
				const char *s = (ev.value > 0) ? "\x1b[5~" : "\x1b[6~";
				vterm_write_pty(t, s, 4);
			}
		}
	}
}

/* ============================================================================
 * Main Loop
 * ============================================================================ */

static volatile sig_atomic_t g_quit = 0;
static void on_signal(int sig) { (void)sig; g_quit = 1; }

int main(int argc, char **argv)
{
	int force_rot = -1;
	int want_hz = 60;
	int benchmark_secs = 0;
	const char *init_cmd = NULL;

	static const struct option opts[] = {
		{ "qwerty", no_argument, NULL, 'q' },
		{ "azerty", no_argument, NULL, 'a' },
		{ "font",   required_argument, NULL, 'f' },
		{ "rot",    required_argument, NULL, 'r' },
		{ "hz",     required_argument, NULL, 'z' },
		{ "user",   required_argument, NULL, 'u' },
		{ "cmd",    required_argument, NULL, 'c' },
		{ "bench",  required_argument, NULL, 'b' },
		{ NULL, 0, NULL, 0 }
	};
	int ch;
	while ((ch = getopt_long(argc, argv, "qaf:r:z:u:c:b:", opts, NULL)) != -1) {
		switch (ch) {
		case 'q': g_swap_qwerty = true; break;
		case 'a': g_swap_qwerty = false; break;
		case 'f': g_font_idx = atoi(optarg) % NUM_RHODIUM_FONTS; break;
		case 'r': force_rot = atoi(optarg); break;
		case 'z': want_hz = atoi(optarg); break;
		case 'u': g_user = optarg; break;
		case 'c': init_cmd = optarg; break;
		case 'b': benchmark_secs = atoi(optarg); break;
		default: break;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);
	signal(SIGPIPE, SIG_IGN);

	/* Detach fbcon from framebuffer so kernel console cursor never fights DRM */
	int tty_fd = open("/dev/tty1", O_RDWR | O_CLOEXEC);
	if (tty_fd >= 0)
		ioctl(tty_fd, KDSETMODE, KD_GRAPHICS);
	write_sysfs_str("/sys/class/vtconsole/vtcon1/bind", "0\n");

	init_palette();
	if (drm_init(&g_drm, want_hz) < 0) {
		fprintf(stderr, "rhodium-term: failed to initialize DRM/KMS\n");
		write_sysfs_str("/sys/class/vtconsole/vtcon1/bind", "1\n");
		if (tty_fd >= 0) {
			ioctl(tty_fd, KDSETMODE, KD_TEXT);
			close(tty_fd);
		}
		return 1;
	}

	int kbd_fd = open_input_by_name("htc-microp-ksc", true);
	int zoom_fd = open_input_by_name("TSSC Zoom Bar", false);
	struct touch_state touch;
	touch_init(&touch);

	/* Determine initial orientation from clamshell slide Hall switch */
	int slide = read_sysfs_int("/sys/bus/i2c/devices/0-0067/slide", 1);
	g_rot = (force_rot >= 0) ? force_rot : (slide ? ROT_LAND_CCW : ROT_PORTRAIT);
	g_backlight = read_sysfs_int("/sys/class/backlight/rhodium-backlight/brightness", 8);
	if (slide)
		write_sysfs_str("/sys/class/leds/rhodium::kbd_backlight/brightness", "1\n");
	sync_hw_leds();

	/* Spawn Tab 1 */
	const struct rhodium_font *f = &rhodium_fonts[g_font_idx];
	int cols = screen_w() / f->w;
	int rows = (screen_h() - STATUS_H) / f->h;
	if (vterm_spawn(&g_tabs[0], cols, rows, init_cmd) < 0) {
		drm_cleanup(&g_drm);
		return 1;
	}
	g_cur_tab = 0;

	refresh_sysinfo();
	render_terminal();

	uint64_t start_ms = now_ms();
	uint8_t rbuf[8192];

	while (!g_quit) {
		if (benchmark_secs > 0 && (now_ms() - start_ms) >= (uint64_t)benchmark_secs * 1000ULL)
			break;

		struct pollfd pfds[3 + MAX_TABS];
		int nfds = 0;
		int idx_kbd = -1, idx_zoom = -1, idx_touch = -1;
		int idx_tab[MAX_TABS];

		if (kbd_fd >= 0) {
			idx_kbd = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = kbd_fd, .events = POLLIN };
		}
		if (zoom_fd >= 0) {
			idx_zoom = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = zoom_fd, .events = POLLIN };
		}
		if (touch.fd >= 0) {
			idx_touch = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = touch.fd, .events = POLLIN };
		}
		for (int i = 0; i < MAX_TABS; i++) {
			idx_tab[i] = -1;
			if (g_tabs[i].active && g_tabs[i].master_fd >= 0) {
				idx_tab[i] = nfds;
				pfds[nfds++] = (struct pollfd){ .fd = g_tabs[i].master_fd, .events = POLLIN };
			}
		}

		int timeout = (g_bell_flash || g_bl_toast_until_ms) ? 100 : 1000;
		int pr = poll(pfds, (nfds_t)nfds, timeout);
		if (pr < 0 && errno != EINTR)
			break;

		/* Physical keyboard + clamshell slide */
		if (idx_kbd >= 0 && (pfds[idx_kbd].revents & POLLIN)) {
			struct input_event ev;
			while (read(kbd_fd, &ev, sizeof(ev)) == sizeof(ev)) {
				if (ev.type == EV_KEY)
					handle_key_event(ev.code, ev.value);
				else if (ev.type == EV_SW && ev.code == SW_KEYPAD_SLIDE)
					handle_slide(ev.value);
			}
		}
		if (idx_zoom >= 0 && (pfds[idx_zoom].revents & POLLIN))
			handle_zoom_events(zoom_fd);
		if (idx_touch >= 0 && (pfds[idx_touch].revents & POLLIN))
			handle_touch_events(&touch);

		/* Drain PTY output across active tabs */
		for (int i = 0; i < MAX_TABS; i++) {
			if (idx_tab[i] < 0)
				continue;
			short rev = pfds[idx_tab[i]].revents;
			if (rev & (POLLIN | POLLHUP)) {
				ssize_t n;
				int budget = 16;
				while (budget-- > 0 &&
				       (n = read(g_tabs[i].master_fd, rbuf, sizeof(rbuf))) > 0) {
					vterm_feed(&g_tabs[i], rbuf, (size_t)n);
				}
				if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
					/* Shell exited: respawn cleanly */
					close(g_tabs[i].master_fd);
					waitpid(g_tabs[i].child_pid, NULL, WNOHANG);
					g_tabs[i].master_fd = -1;
					g_tabs[i].active = false;
					if (i == g_cur_tab && !benchmark_secs) {
						const struct rhodium_font *cf = &rhodium_fonts[g_font_idx];
						vterm_spawn(&g_tabs[i], screen_w() / cf->w,
							    (screen_h() - STATUS_H) / cf->h, NULL);
					}
				}
			}
		}

		if (g_bell_flash && now_ms() >= g_bell_until_ms) {
			g_bell_flash = false;
			g_status_dirty = true;
		}
		if (g_bl_toast_until_ms && now_ms() >= g_bl_toast_until_ms) {
			g_bl_toast_until_ms = 0;
			g_status_dirty = true;
		}
		refresh_sysinfo();
		render_terminal();
	}

	if (benchmark_secs > 0) {
		printf("rhodium-term stats: rot=%d font=%s (%dx%d) partial=%u (min=%u us) full=%u cur_hz=%d\n",
		       g_rot, rhodium_fonts[g_font_idx].name,
		       g_tabs[0].cols, g_tabs[0].rows,
		       g_drm.partial_commits, g_drm.min_partial_us,
		       g_drm.full_commits, g_drm.cur_hz);
	}

	/* Clean teardown */
	write_sysfs_str("/sys/class/leds/rhodium::caps/brightness", "0\n");
	write_sysfs_str("/sys/class/leds/rhodium::fn/brightness", "0\n");
	if (kbd_fd >= 0) {
		ioctl(kbd_fd, EVIOCGRAB, (void *)0);
		close(kbd_fd);
	}
	if (zoom_fd >= 0) close(zoom_fd);
	if (touch.fd >= 0) close(touch.fd);
	for (int i = 0; i < MAX_TABS; i++) {
		if (g_tabs[i].active) {
			if (g_tabs[i].master_fd >= 0) close(g_tabs[i].master_fd);
			if (g_tabs[i].child_pid > 0) {
				kill(g_tabs[i].child_pid, SIGHUP);
				waitpid(g_tabs[i].child_pid, NULL, WNOHANG);
			}
		}
		free(g_tabs[i].grid);
		free(g_tabs[i].alt_grid);
		free(g_tabs[i].dirty);
		free(g_tabs[i].sb);
	}
	drm_cleanup(&g_drm);
	write_sysfs_str("/sys/class/vtconsole/vtcon1/bind", "1\n");
	if (tty_fd >= 0) {
		ioctl(tty_fd, KDSETMODE, KD_TEXT);
		close(tty_fd);
	}
	return 0;
}
