// SPDX-License-Identifier: GPL-2.0-only
/*
 * gkiw-touch - touchscreen event and visual test.
 *
 * Finds the evdev touchscreen (the FocalTech FT6436 reports as EP0110M09),
 * prints every contact down/move/up with coordinates and pressure, and
 * tracks the observed coordinate range.  When the MDP3 DRM display is
 * available it also shows a full-screen grid with live touch markers and
 * short trails (use -n for console-only).  Contacts whose raw Y is beyond
 * the display range are reported as the capacitive MENU/HOME/BACK keys
 * (left/center/right thirds) and highlighted in a bottom key strip.
 *
 *   gkiw-touch [-d /dev/input/eventN] [-t seconds] [-n] [-v] [-q] [-r WxH]
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/input.h>

#ifndef DRM_FORMAT_XRGB8888
#define DRM_FORMAT_XRGB8888	0x34325258
#endif
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR	0
#endif

#define MAX_COUNT	8
#define MAX_SLOTS	16
#define MAX_TRAIL	48
#define MAX_EVENTS	64

static volatile sig_atomic_t stop_flag;

static void on_signal(int sig)
{
	(void)sig;
	stop_flag = 1;
}

struct touch_slot {
	int present;
	int tracking_id;
	int x, y;
	int pressure;
	int pending_down;
	int pending_up;
	int changed;
	int button;
	int last_button;
	int trail_count;
	int trail_x[MAX_TRAIL];
	int trail_y[MAX_TRAIL];
};

struct touch_state {
	int slots;
	int cur_slot;
	int mt_protocol;
	int btn_touch;
	int xmin, xmax, ymin, ymax;
	struct touch_slot slot[MAX_SLOTS];

	int visible;
	int draws;
	int max_contacts;
	int events;
	int min_x, max_x, min_y, max_y;
	int have_range;
};

struct fbdisplay {
	int fd;
	int card_idx;
	int active;
	int have_saved;
	uint32_t crtc_id;
	uint32_t connector_id;
	uint32_t saved_fb_id;
	struct drm_mode_modeinfo mode;
	uint32_t handle;
	uint32_t fb_id;
	uint32_t pitch;
	uint32_t width, height;
	size_t size;
	uint32_t *pixels;
	uint32_t *bg;
};

static const uint32_t slot_colors[MAX_SLOTS] = {
	0x00ff4040, 0x0040ff40, 0x004080ff, 0x00ffff40,
	0x00ff40ff, 0x0040ffff, 0x00ff9040, 0x00c080ff,
	0x00ffffff, 0x00ffa0a0, 0x00a0ffa0, 0x00a0c0ff,
};

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int ret = ioctl(fd, req, arg);

	if (ret < 0)
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return ret;
}

/* ---------------- DRM / MDP3 framebuffer ---------------- */

static void fb_px(struct fbdisplay *d, uint32_t *buf, int x, int y,
		  uint32_t color)
{
	if (x < 0 || y < 0 || x >= (int)d->width || y >= (int)d->height)
		return;
	buf[(size_t)y * (d->pitch / 4) + x] = color;
}

static void fb_fill_rect(struct fbdisplay *d, uint32_t *buf, int x0, int y0,
			 int x1, int y1, uint32_t color)
{
	int x, y;

	if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
	if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 >= (int)d->width) x1 = d->width - 1;
	if (y1 >= (int)d->height) y1 = d->height - 1;
	for (y = y0; y <= y1; y++)
		for (x = x0; x <= x1; x++)
			fb_px(d, buf, x, y, color);
}

static void fb_line(struct fbdisplay *d, uint32_t *buf, int x0, int y0,
		    int x1, int y1, uint32_t color, int thick)
{
	int dx = x1 - x0, dy = y1 - y0;
	int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
	int err = (dx < 0 ? -dx : dx) - (dy < 0 ? -dy : dy);
	int e2, r = thick / 2;

	for (;;) {
		fb_fill_rect(d, buf, x0 - r, y0 - r, x0 + r, y0 + r, color);
		if (x0 == x1 && y0 == y1)
			break;
		e2 = 2 * err;
		if (e2 > -dy) { err -= dy; x0 += sx; }
		if (e2 < dx) { err += dx; y0 += sy; }
	}
}

static void fb_circle(struct fbdisplay *d, uint32_t *buf, int cx, int cy,
		      int r, uint32_t color, int filled)
{
	int x, y, r2 = r * r;

	for (y = -r; y <= r; y++) {
		for (x = -r; x <= r; x++) {
			int d2 = x * x + y * y;

			if (filled) {
				if (d2 <= r2)
					fb_px(d, buf, cx + x, cy + y, color);
			} else if (d2 <= r2 && d2 >= (r - 2) * (r - 2)) {
				fb_px(d, buf, cx + x, cy + y, color);
			}
		}
	}
}

static int display_setcrtc(struct fbdisplay *d, uint32_t fb_id)
{
	struct drm_mode_crtc crtc;

	memset(&crtc, 0, sizeof(crtc));
	crtc.crtc_id = d->crtc_id;
	crtc.fb_id = fb_id;
	crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&d->connector_id;
	crtc.count_connectors = 1;
	memcpy(&crtc.mode, &d->mode, sizeof(crtc.mode));
	crtc.mode_valid = 1;
	return xioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &crtc, "setcrtc");
}

static void paint_background(struct fbdisplay *d)
{
	uint32_t bg = 0x0012161e;
	uint32_t grid = 0x00283040;
	uint32_t border = 0x006080a0;
	uint32_t center = 0x00385068;
	int x, y;

	for (y = 0; y < (int)d->height; y++)
		for (x = 0; x < (int)d->width; x++)
			d->bg[(size_t)y * (d->pitch / 4) + x] = bg;

	for (x = d->width / 8; x < (int)d->width; x += d->width / 8)
		for (y = 0; y < (int)d->height; y++)
			fb_px(d, d->bg, x, y, grid);
	for (y = d->height / 8; y < (int)d->height; y += d->height / 8)
		for (x = 0; x < (int)d->width; x++)
			fb_px(d, d->bg, x, y, grid);

	fb_line(d, d->bg, 0, 0, d->width - 1, 0, border, 3);
	fb_line(d, d->bg, 0, d->height - 1, d->width - 1,
		d->height - 1, border, 3);
	fb_line(d, d->bg, 0, 0, 0, d->height - 1, border, 3);
	fb_line(d, d->bg, d->width - 1, 0, d->width - 1,
		d->height - 1, border, 3);
	fb_line(d, d->bg, d->width / 2, 0, d->width / 2,
		d->height - 1, center, 1);
	fb_line(d, d->bg, 0, d->height / 2, d->width - 1,
		d->height / 2, center, 1);

	/* Capacitive key strip: left=MENU, center=HOME, right=BACK. */
	{
		int bw = d->width / 3;
		int y0 = d->height - 82, y1 = d->height - 14;
		int k;

		for (k = 0; k < 3; k++) {
			int x0 = k * bw + 18, x1 = (k + 1) * bw - 18;

			fb_fill_rect(d, d->bg, x0, y0, x1, y1, 0x00262e3a);
			fb_line(d, d->bg, x0, y0, x1, y0, border, 2);
			fb_line(d, d->bg, x0, y1, x1, y1, border, 2);
			fb_line(d, d->bg, x0, y0, x0, y1, border, 2);
			fb_line(d, d->bg, x1, y0, x1, y1, border, 2);
		}
	}
}

static void display_close(struct fbdisplay *d)
{
	if (d->active && d->have_saved && d->saved_fb_id)
		display_setcrtc(d, d->saved_fb_id);
	if (d->fb_id)
		ioctl(d->fd, DRM_IOCTL_MODE_RMFB, &d->fb_id);
	if (d->handle)
		ioctl(d->fd, DRM_IOCTL_GEM_CLOSE, &d->handle);
	if (d->pixels && d->pixels != MAP_FAILED)
		munmap(d->pixels, d->size);
	free(d->bg);
	if (d->fd >= 0)
		close(d->fd);
	memset(d, 0, sizeof(*d));
	d->fd = -1;
}

static int display_open(struct fbdisplay *d)
{
	struct drm_mode_card_res res;
	struct drm_mode_get_connector conn;
	struct drm_mode_get_encoder enc;
	struct drm_mode_modeinfo modes[MAX_COUNT];
	struct drm_mode_crtc cur;
	struct drm_mode_create_dumb create;
	struct drm_mode_map_dumb mapd;
	struct drm_mode_fb_cmd2 fb;
	uint32_t crtcs[MAX_COUNT] = { 0 }, conns[MAX_COUNT] = { 0 };
	uint32_t encoders[MAX_COUNT] = { 0 };
	uint32_t min_pitch;
	int card, i;

	memset(d, 0, sizeof(*d));
	d->fd = -1;

	for (card = 0; card < 8; card++) {
		char path[64];
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", card);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(&res, 0, sizeof(res));
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 &&
		    res.count_crtcs > 0) {
			d->fd = fd;
			d->card_idx = card;
			break;
		}
		close(fd);
	}
	if (d->fd < 0)
		return -1;

	memset(&res, 0, sizeof(res));
	res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
	res.count_crtcs = MAX_COUNT;
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.count_connectors = MAX_COUNT;
	res.encoder_id_ptr = (uint64_t)(uintptr_t)encoders;
	res.count_encoders = MAX_COUNT;
	if (xioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &res, "getresources"))
		goto fail;

	for (i = 0; i < (int)res.count_connectors && i < MAX_COUNT; i++) {
		memset(&conn, 0, sizeof(conn));
		memset(modes, 0, sizeof(modes));
		conn.connector_id = conns[i];
		conn.count_modes = MAX_COUNT;
		conn.modes_ptr = (uint64_t)(uintptr_t)modes;
		if (xioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn,
			   "getconnector"))
			goto fail;
		if (conn.connection == 1 && conn.count_modes > 0) {
			d->connector_id = conn.connector_id;
			d->mode = modes[0];
			memset(&enc, 0, sizeof(enc));
			enc.encoder_id = conn.encoder_id;
			if (xioctl(d->fd, DRM_IOCTL_MODE_GETENCODER, &enc,
				   "getencoder"))
				goto fail;
			d->crtc_id = enc.crtc_id;
			if (!d->crtc_id && res.count_crtcs)
				d->crtc_id = crtcs[0];
			break;
		}
	}
	if (!d->connector_id || !d->crtc_id)
		goto fail;

	memset(&cur, 0, sizeof(cur));
	cur.crtc_id = d->crtc_id;
	if (ioctl(d->fd, DRM_IOCTL_MODE_GETCRTC, &cur) == 0 && cur.fb_id) {
		d->saved_fb_id = cur.fb_id;
		d->have_saved = 1;
	}

	d->width = d->mode.hdisplay;
	d->height = d->mode.vdisplay;
	min_pitch = d->width * 4;
	d->pitch = (min_pitch + 127) & ~127u;

	memset(&create, 0, sizeof(create));
	create.width = d->pitch / 4;
	create.height = d->height;
	create.bpp = 32;
	if (xioctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create, "create_dumb"))
		goto fail;
	d->handle = create.handle;
	d->pitch = create.pitch;

	memset(&mapd, 0, sizeof(mapd));
	mapd.handle = d->handle;
	if (xioctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &mapd, "map_dumb"))
		goto fail;
	d->size = (size_t)d->pitch * d->height;
	d->pixels = mmap(NULL, d->size, PROT_READ | PROT_WRITE, MAP_SHARED,
			 d->fd, mapd.offset);
	if (d->pixels == MAP_FAILED) {
		perror("mmap framebuffer");
		d->pixels = NULL;
		goto fail;
	}

	memset(&fb, 0, sizeof(fb));
	fb.width = d->width;
	fb.height = d->height;
	fb.pixel_format = DRM_FORMAT_XRGB8888;
	fb.handles[0] = d->handle;
	fb.pitches[0] = d->pitch;
	fb.offsets[0] = 0;
	fb.modifier[0] = DRM_FORMAT_MOD_LINEAR;
	if (xioctl(d->fd, DRM_IOCTL_MODE_ADDFB2, &fb, "addfb2"))
		goto fail;
	d->fb_id = fb.fb_id;

	d->bg = malloc(d->size);
	if (!d->bg) {
		perror("malloc background");
		goto fail;
	}
	paint_background(d);
	memcpy(d->pixels, d->bg, d->size);
	if (display_setcrtc(d, d->fb_id))
		goto fail;
	d->active = 1;
	printf("display: card%d %ux%u pitch %u fb %u\n", d->card_idx,
	       d->width, d->height, d->pitch, d->fb_id);
	fflush(stdout);
	return 0;

fail:
	display_close(d);
	return -1;
}

static int map_touch_coord(int v, int vmin, int vmax, int out_max)
{
	long span = (long)vmax - vmin;
	long out;

	if (span <= 0)
		return 0;
	out = ((long)v - vmin) * (out_max - 1) / span;
	if (out < 0)
		out = 0;
	if (out >= out_max)
		out = out_max - 1;
	return (int)out;
}

static void display_paint(struct fbdisplay *d, struct touch_state *st)
{
	int i, j;

	if (!d->active)
		return;
	memcpy(d->pixels, d->bg, d->size);
	for (i = 0; i < st->slots; i++) {
		struct touch_slot *s = &st->slot[i];
		uint32_t color = slot_colors[i % MAX_SLOTS];
		int sx, sy, r;

		if (!s->present)
			continue;
		if (s->button >= 1 && s->button <= 3) {
			int bw = d->width / 3;
			int x0 = (s->button - 1) * bw + 18;
			int x1 = s->button * bw - 18;
			int y0 = d->height - 82, y1 = d->height - 14;

			fb_fill_rect(d, d->pixels, x0, y0, x1, y1, color);
			continue;
		}
		for (j = 0; j < s->trail_count; j++) {
			r = 3 + 9 * (j + 1) / (s->trail_count + 1);
			fb_circle(d, d->pixels, s->trail_x[j], s->trail_y[j],
				  r, color, 1);
		}
		sx = map_touch_coord(s->x, st->xmin, st->xmax, d->width);
		sy = map_touch_coord(s->y, st->ymin, st->ymax, d->height);
		fb_line(d, d->pixels, sx - 55, sy, sx + 55, sy, color, 3);
		fb_line(d, d->pixels, sx, sy - 55, sx, sy + 55, color, 3);
		fb_circle(d, d->pixels, sx, sy, 20, color, 0);
		fb_circle(d, d->pixels, sx, sy, 7, color, 1);
	}
}

/* ---------------- evdev touch handling ---------------- */

static int bit_test(const unsigned char *bits, int bit)
{
	return (bits[bit / 8] >> (bit % 8)) & 1;
}

static int abs_range(int fd, int axis, int *min, int *max)
{
	struct input_absinfo ai;

	memset(&ai, 0, sizeof(ai));
	if (ioctl(fd, EVIOCGABS(axis), &ai) < 0)
		return -1;
	if (ai.maximum <= ai.minimum)
		return -1;
	*min = ai.minimum;
	*max = ai.maximum;
	return 0;
}

static int open_touch_device(const char *want_path, struct touch_state *st,
			     char *devpath, size_t devpath_len,
			     char *devname, size_t devname_len)
{
	int pass, fd = -1, best_score = -1;
	int best_xmin = 0, best_xmax = 0, best_ymin = 0, best_ymax = 0;
	int best_mt = 0, best_slots = 1;

	for (pass = 0; pass < (want_path ? 1 : 32); pass++) {
		char path[64];
		char name[256];
		unsigned char evbits[(EV_MAX + 7) / 8];
		unsigned char absbits[(ABS_MAX + 7) / 8];
		struct input_absinfo nslots;
		int has_mtx, has_x, has_slot, xmin = 0, xmax = 0;
		int ymin = 0, ymax = 0, score, nslots_count = 1;
		int cfd;

		if (want_path)
			snprintf(path, sizeof(path), "%s", want_path);
		else
			snprintf(path, sizeof(path), "/dev/input/event%d", pass);

		cfd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (cfd < 0) {
			if (want_path) {
				fprintf(stderr, "open %s: %s\n", path,
					strerror(errno));
				return -1;
			}
			continue;
		}

		memset(name, 0, sizeof(name));
		if (ioctl(cfd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
			close(cfd);
			if (want_path)
				return -1;
			continue;
		}
		memset(evbits, 0, sizeof(evbits));
		memset(absbits, 0, sizeof(absbits));
		if (ioctl(cfd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0 ||
		    ioctl(cfd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0) {
			close(cfd);
			if (want_path)
				return -1;
			continue;
		}
		has_mtx = bit_test(absbits, ABS_MT_POSITION_X) &&
			  bit_test(absbits, ABS_MT_POSITION_Y);
		has_x = bit_test(absbits, ABS_X) && bit_test(absbits, ABS_Y);
		if (!has_mtx && !has_x) {
			close(cfd);
			if (want_path) {
				fprintf(stderr, "%s (%s) has no touch axes\n",
					path, name);
				return -1;
			}
			continue;
		}

		if (has_mtx) {
			if (abs_range(cfd, ABS_MT_POSITION_X, &xmin, &xmax) ||
			    abs_range(cfd, ABS_MT_POSITION_Y, &ymin, &ymax)) {
				close(cfd);
				if (want_path)
					return -1;
				continue;
			}
		} else if (abs_range(cfd, ABS_X, &xmin, &xmax) ||
			   abs_range(cfd, ABS_Y, &ymin, &ymax)) {
			close(cfd);
			if (want_path)
				return -1;
			continue;
		}

		has_slot = bit_test(absbits, ABS_MT_SLOT);
		memset(&nslots, 0, sizeof(nslots));
		if (has_slot &&
		    ioctl(cfd, EVIOCGABS(ABS_MT_SLOT), &nslots) == 0 &&
		    nslots.maximum >= 0)
			nslots_count = nslots.maximum + 1;
		if (nslots_count < 1)
			nslots_count = 1;
		if (nslots_count > MAX_SLOTS)
			nslots_count = MAX_SLOTS;

		score = has_mtx ? 2 : 0;
		if (strstr(name, "touch") || strstr(name, "Touch") ||
		    strstr(name, "EP0110") || strstr(name, "FT"))
			score += 2;

		if (want_path || score > best_score) {
			if (fd >= 0)
				close(fd);
			fd = cfd;
			best_score = score;
			best_xmin = xmin;
			best_xmax = xmax;
			best_ymin = ymin;
			best_ymax = ymax;
			best_mt = has_mtx;
			best_slots = nslots_count;
			snprintf(devpath, devpath_len, "%s", path);
			snprintf(devname, devname_len, "%s", name);
			if (want_path)
				break;
		} else {
			close(cfd);
		}
	}

	if (fd < 0)
		return -1;
	st->xmin = best_xmin;
	st->xmax = best_xmax;
	st->ymin = best_ymin;
	st->ymax = best_ymax;
	st->slots = best_slots;
	st->mt_protocol = best_mt;
	st->cur_slot = 0;
	return fd;
}

static const char *button_name(int button)
{
	static const char *names[] = { "", "MENU", "HOME", "BACK" };

	if (button >= 1 && button <= 3)
		return names[button];
	return "?";
}

static void log_event(int slot, const char *what, struct touch_slot *s,
		      int quiet)
{
	if (!quiet) {
		printf("slot %d %-4s x=%4d y=%4d p=%4d\n", slot, what,
		       s->x, s->y, s->pressure);
		fflush(stdout);
	}
}

static void log_key(int slot, const char *what, struct touch_slot *s,
		    int quiet)
{
	if (!quiet) {
		printf("slot %d %-4s x=%4d y=%4d button=%s\n", slot, what,
		       s->x, s->y, button_name(s->button));
		fflush(stdout);
	}
}

static void flush_frame(struct touch_state *st, struct fbdisplay *dpy,
			int quiet)
{
	int i, active = 0;

	for (i = 0; i < st->slots; i++) {
		struct touch_slot *s = &st->slot[i];

		if (s->pending_up) {
			if (s->button)
				log_key(i, "UP", s, quiet);
			else
				log_event(i, "UP", s, quiet);
			s->pending_up = 0;
			s->changed = 0;
			s->pending_down = 0;
			s->button = 0;
			s->last_button = 0;
			s->trail_count = 0;
			s->present = 0;
			continue;
		}
		if (s->present && (s->pending_down || s->changed)) {
			int is_button = s->y > st->ymax;

			if (is_button) {
				int span = st->xmax - st->xmin + 1;
				int zone = span > 0 ?
					(s->x - st->xmin) * 3 / span : 0;

				if (zone < 0)
					zone = 0;
				if (zone > 2)
					zone = 2;
				s->button = zone + 1;
				if (s->pending_down) {
					log_key(i, "DOWN", s, quiet);
					st->events++;
				} else if (s->button != s->last_button) {
					log_key(i, "MOVE", s, quiet);
				}
				s->last_button = s->button;
				s->pending_down = 0;
				s->changed = 0;
				continue;
			}
			s->button = 0;
			s->last_button = 0;
			if (s->pending_down) {
				log_event(i, "DOWN", s, quiet);
				st->events++;
				s->trail_count = 0;
			} else {
				log_event(i, "MOVE", s, quiet);
			}
			if (!st->have_range) {
				st->min_x = st->max_x = s->x;
				st->min_y = st->max_y = s->y;
				st->have_range = 1;
			} else {
				if (s->x < st->min_x) st->min_x = s->x;
				if (s->x > st->max_x) st->max_x = s->x;
				if (s->y < st->min_y) st->min_y = s->y;
				if (s->y > st->max_y) st->max_y = s->y;
			}
			if (dpy->active) {
				int sx = map_touch_coord(s->x, st->xmin, st->xmax,
							 dpy->width);
				int sy = map_touch_coord(s->y, st->ymin, st->ymax,
							 dpy->height);
				if (s->trail_count >= MAX_TRAIL) {
					memmove(s->trail_x, s->trail_x + 1,
						(MAX_TRAIL - 1) * sizeof(int));
					memmove(s->trail_y, s->trail_y + 1,
						(MAX_TRAIL - 1) * sizeof(int));
					s->trail_count = MAX_TRAIL - 1;
				}
				s->trail_x[s->trail_count] = sx;
				s->trail_y[s->trail_count] = sy;
				s->trail_count++;
			}
			s->pending_down = 0;
			s->changed = 0;
		}
		if (s->present)
			active++;
	}
	if (active > st->max_contacts)
		st->max_contacts = active;
	st->visible = active;
	if (dpy->active) {
		display_paint(dpy, st);
		st->draws++;
	}
}

static void handle_abs(struct touch_state *st, const struct input_event *ev)
{
	struct touch_slot *s;

	if (ev->code == ABS_MT_SLOT) {
		if (ev->value >= 0 && ev->value < st->slots)
			st->cur_slot = ev->value;
		return;
	}
	if (ev->code == ABS_MT_TRACKING_ID) {
		s = &st->slot[st->cur_slot];
		if (ev->value >= 0) {
			if (!s->present) {
				s->present = 1;
				s->pending_down = 1;
				s->trail_count = 0;
			}
			s->tracking_id = ev->value;
			s->changed = 1;
		} else {
			if (s->present) {
				s->pending_up = 1;
				s->changed = 1;
			}
			s->tracking_id = -1;
		}
		return;
	}

	s = &st->slot[st->cur_slot];
	switch (ev->code) {
	case ABS_MT_POSITION_X:
		s->x = ev->value;
		s->changed = 1;
		break;
	case ABS_MT_POSITION_Y:
		s->y = ev->value;
		s->changed = 1;
		break;
	case ABS_MT_PRESSURE:
		s->pressure = ev->value;
		s->changed = 1;
		break;
	case ABS_X:
		if (!st->mt_protocol) {
			s->x = ev->value;
			s->changed = 1;
		}
		break;
	case ABS_Y:
		if (!st->mt_protocol) {
			s->y = ev->value;
			s->changed = 1;
		}
		break;
	case ABS_PRESSURE:
		s->pressure = ev->value;
		s->changed = 1;
		break;
	default:
		break;
	}
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s [-d /dev/input/eventN] [-t seconds] [-n] [-v] [-q] [-r WxH]\n"
		"  -d DEV   use this evdev node instead of auto-detecting\n"
		"  -t SEC   stop after SEC seconds (default: until Ctrl-C)\n"
		"  -n       console only, do not draw on the display\n"
		"  -v       print raw input events\n"
		"  -q       suppress per-contact lines (summary only)\n"
		"  -r WxH   override raw display coordinate size (e.g. 1080x1920)\n",
		argv0);
}

int main(int argc, char **argv)
{
	struct touch_state st;
	struct fbdisplay dpy;
	struct pollfd pfd;
	const char *want_path = NULL;
	char devpath[64] = "?";
	char devname[256] = "?";
	int use_display = 1, quiet = 0, verbose = 0;
	int timeout = 0, raw_w = 0, raw_h = 0, fd = -1, i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	memset(&st, 0, sizeof(st));
	memset(&dpy, 0, sizeof(dpy));
	dpy.fd = -1;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-d") && i + 1 < argc) {
			want_path = argv[++i];
		} else if (!strcmp(argv[i], "-t") && i + 1 < argc) {
			timeout = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-n")) {
			use_display = 0;
		} else if (!strcmp(argv[i], "-v")) {
			verbose = 1;
		} else if (!strcmp(argv[i], "-q")) {
			quiet = 1;
		} else if (!strcmp(argv[i], "-r") && i + 1 < argc) {
			if (sscanf(argv[++i], "%dx%d", &raw_w, &raw_h) != 2 ||
			    raw_w < 2 || raw_h < 2) {
				usage(argv[0]);
				return 1;
			}
		} else if (!strcmp(argv[i], "-h") ||
			   !strcmp(argv[i], "--help")) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 1;
		}
	}

	fd = open_touch_device(want_path, &st, devpath, sizeof(devpath),
			       devname, sizeof(devname));
	if (fd < 0) {
		fprintf(stderr, "no touchscreen input device found\n");
		return 2;
	}
	if (raw_w > 0 && raw_h > 0) {
		st.xmin = 0;
		st.xmax = raw_w - 1;
		st.ymin = 0;
		st.ymax = raw_h - 1;
	}
	printf("touch: %s (%s) x=%d..%d y=%d..%d slots=%d\n",
	       devpath, devname, st.xmin, st.xmax, st.ymin, st.ymax,
	       st.slots);
	fflush(stdout);

	if (use_display) {
		if (display_open(&dpy) < 0) {
			fprintf(stderr,
				"display unavailable; continuing in console mode\n");
			use_display = 0;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGALRM, on_signal);
	if (timeout > 0)
		alarm(timeout);

	pfd.fd = fd;
	pfd.events = POLLIN;
	while (!stop_flag) {
		struct input_event evs[MAX_EVENTS];
		int r, n, k;

		r = poll(&pfd, 1, 500);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			break;
		}
		if (r == 0)
			continue;
		n = read(fd, evs, sizeof(evs));
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR)
				continue;
			if (errno != ENODEV)
				perror("read");
			break;
		}
		if (n == 0)
			continue;
		k = n / (int)sizeof(evs[0]);
		for (i = 0; i < k; i++) {
			const struct input_event *ev = &evs[i];

			if (verbose && ev->type != EV_SYN)
				printf("raw: type=%u code=%u value=%d\n",
				       ev->type, ev->code, ev->value);
			if (ev->type == EV_ABS) {
				handle_abs(&st, ev);
			} else if (ev->type == EV_KEY &&
				   ev->code == BTN_TOUCH) {
				st.btn_touch = ev->value;
				if (!st.mt_protocol && ev->value == 1 &&
				    !st.slot[0].present) {
					st.slot[0].present = 1;
					st.slot[0].pending_down = 1;
					st.slot[0].changed = 1;
				} else if (!st.mt_protocol && ev->value == 0 &&
					   st.slot[0].present) {
					st.slot[0].pending_up = 1;
					st.slot[0].changed = 1;
				}
			} else if (ev->type == EV_SYN &&
				   ev->code == SYN_REPORT) {
				flush_frame(&st, &dpy, quiet);
			}
		}
	}

	if (timeout > 0)
		alarm(0);
	close(fd);
	display_close(&dpy);

	if (st.have_range)
		printf("summary: contacts=%d max_contacts=%d x=%d..%d y=%d..%d draws=%d%s\n",
		       st.events, st.max_contacts, st.min_x, st.max_x,
		       st.min_y, st.max_y, st.draws,
		       quiet ? " (quiet)" : "");
	else
		printf("summary: contacts=0 max_contacts=0 no touches observed draws=%d\n",
		       st.draws);
	return 0;
}
