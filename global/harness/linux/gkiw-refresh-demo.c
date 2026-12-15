// SPDX-License-Identifier: GPL-2.0-only
/*
 * gkiw-refresh-demo - visualise the MDP3 panel refresh rate.
 *
 * mmap's /dev/fb0, paces drawing on the MDP3 CRTC vblank and animates
 * several high-contrast bars with time-based motion, so 60/90/100 Hz
 * look distinctly different.  The on-screen FPS and HZ counters and the
 * optional --cycle mode make the comparison self-contained.
 *
 * Usage: gkiw-refresh-demo [--cycle] [--rate N] [--seconds N]
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <linux/fb.h>
#include <drm/drm.h>

#define MAX_W 1024
#define MAX_H 2048

static volatile sig_atomic_t stop_flag;

static void on_signal(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static double now_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int ret = ioctl(fd, req, arg);

	if (ret < 0)
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return ret;
}

static int find_drm_card(int *card_idx)
{
	char path[64];
	int i;

	for (i = 0; i < 8; i++) {
		struct drm_mode_card_res res = { 0 };
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 &&
		    res.count_crtcs > 0) {
			*card_idx = i;
			return fd;
		}
		close(fd);
	}
	return -1;
}

static void set_refresh_rate(const char *path, unsigned int hz)
{
	char buf[16];
	int fd = open(path, O_WRONLY);

	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return;
	}
	snprintf(buf, sizeof(buf), "%u\n", hz);
	if (write(fd, buf, strlen(buf)) < 0)
		fprintf(stderr, "write %s: %s\n", path, strerror(errno));
	close(fd);
}

static int read_refresh_rate(const char *path)
{
	char buf[32];
	int fd, n;
	double v;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = 0;
	v = strtod(buf, NULL);
	return (int)(v + 0.5);
}

struct framebuffer {
	int fd;
	unsigned char *pix;
	unsigned int width, height, stride, bpp;
	size_t size;
};

static int fb_open(struct framebuffer *fb)
{
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;

	memset(fb, 0, sizeof(*fb));
	fb->fd = open("/dev/fb0", O_RDWR);
	if (fb->fd < 0) {
		perror("open /dev/fb0");
		return -1;
	}
	if (xioctl(fb->fd, FBIOGET_VSCREENINFO, &var, "FBIOGET_VSCREENINFO") ||
	    xioctl(fb->fd, FBIOGET_FSCREENINFO, &fix, "FBIOGET_FSCREENINFO"))
		return -1;

	fb->width = var.xres;
	fb->height = var.yres;
	fb->stride = fix.line_length;
	fb->bpp = var.bits_per_pixel;
	fb->size = fb->stride * fb->height;
	fb->pix = mmap(NULL, fb->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		       fb->fd, 0);
	if (fb->pix == MAP_FAILED) {
		perror("mmap /dev/fb0");
		return -1;
	}
	return 0;
}

static inline void put_px(struct framebuffer *fb, unsigned int x,
			  unsigned int y, unsigned int rgb)
{
	unsigned char *p;

	if (x >= fb->width || y >= fb->height)
		return;
	p = fb->pix + y * fb->stride + x * (fb->bpp / 8);
	if (fb->bpp == 32) {
		p[0] = rgb & 0xff;
		p[1] = (rgb >> 8) & 0xff;
		p[2] = (rgb >> 16) & 0xff;
		p[3] = 0;
	} else if (fb->bpp == 24) {
		p[0] = rgb & 0xff;
		p[1] = (rgb >> 8) & 0xff;
		p[2] = (rgb >> 16) & 0xff;
	} else {
		uint16_t v = ((rgb >> 19) << 11) |
			     (((rgb >> 10) & 0x3f) << 5) |
			     ((rgb >> 3) & 0x1f);
		*(uint16_t *)p = v;
	}
}

static inline unsigned int bg_color(unsigned int y)
{
	unsigned int band = (y / 64) & 1;
	unsigned int g = band ? 26 : 12;

	return (g << 16) | (g << 8) | (g + 8);
}

static void fill_bg_rect(struct framebuffer *fb, int x, int y, int w, int h)
{
	unsigned int yy, xx;
	int x0 = x < 0 ? 0 : (unsigned int)x;
	int y0 = y < 0 ? 0 : (unsigned int)y;
	int x1 = x + w;
	int y1 = y + h;

	if (x1 > (int)fb->width)
		x1 = fb->width;
	if (y1 > (int)fb->height)
		y1 = fb->height;
	for (yy = y0; yy < (unsigned int)y1; yy++)
		for (xx = x0; xx < (unsigned int)x1; xx++)
			put_px(fb, xx, yy, bg_color(yy));
}

static void fill_rect(struct framebuffer *fb, int x, int y, int w, int h,
		      unsigned int rgb)
{
	unsigned int yy, xx;
	int x0 = x < 0 ? 0 : (unsigned int)x;
	int y0 = y < 0 ? 0 : (unsigned int)y;
	int x1 = x + w;
	int y1 = y + h;

	if (x1 > (int)fb->width)
		x1 = fb->width;
	if (y1 > (int)fb->height)
		y1 = fb->height;
	for (yy = y0; yy < (unsigned int)y1; yy++)
		for (xx = x0; xx < (unsigned int)x1; xx++)
			put_px(fb, xx, yy, rgb);
}

/* Minimal 5x7 bitmap font for digits, FPS, HZ and space. */
struct glyph {
	char ch;
	uint8_t rows[7];
};

static const struct glyph glyphs[] = {
	{ '0', { 0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e } },
	{ '1', { 0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e } },
	{ '2', { 0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f } },
	{ '3', { 0x1e, 0x01, 0x01, 0x0e, 0x01, 0x01, 0x1e } },
	{ '4', { 0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02 } },
	{ '5', { 0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e } },
	{ '6', { 0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e } },
	{ '7', { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
	{ '8', { 0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e } },
	{ '9', { 0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c } },
	{ 'F', { 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10 } },
	{ 'P', { 0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10 } },
	{ 'S', { 0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e } },
	{ 'H', { 0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 } },
	{ 'Z', { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f } },
	{ ' ', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } },
};

static const struct glyph *find_glyph(char c)
{
	unsigned int i;

	for (i = 0; i < sizeof(glyphs) / sizeof(glyphs[0]); i++)
		if (glyphs[i].ch == c)
			return &glyphs[i];
	return &glyphs[sizeof(glyphs) / sizeof(glyphs[0]) - 1];
}

static void draw_text(struct framebuffer *fb, int x, int y, int scale,
		      const char *s, unsigned int rgb)
{
	for (; *s; s++) {
		const struct glyph *g = find_glyph(*s);
		int row, col;

		for (row = 0; row < 7; row++)
			for (col = 0; col < 5; col++)
				if (g->rows[row] & (1 << (4 - col)))
					fill_rect(fb, x + col * scale,
						  y + row * scale,
						  scale, scale, rgb);
		x += 6 * scale;
	}
}

struct moving_bar {
	int vertical;
	int width;
	int height;
	double period;
	double phase;
	unsigned int color;
	int prev_pos;
	int cur_pos;
};

static int triangle_pos(double t, double period, double phase, int range)
{
	double p = fmod(t / period + phase, 1.0);
	double v;

	if (p < 0)
		p += 1.0;
	if (p < 0.5)
		v = p * 2.0;
	else
		v = (1.0 - p) * 2.0;
	return (int)(v * range + 0.5);
}

static void erase_bar(struct framebuffer *fb, const struct moving_bar *b)
{
	if (b->prev_pos < 0)
		return;
	if (b->vertical)
		fill_bg_rect(fb, b->prev_pos, 260, b->width, fb->height - 260);
	else
		fill_bg_rect(fb, 0, b->prev_pos, fb->width, b->height);
}

static void draw_bar(struct framebuffer *fb, struct moving_bar *b, double t)
{
	int range;

	b->prev_pos = b->cur_pos;
	if (b->vertical) {
		range = (int)fb->width - b->width;
		b->cur_pos = triangle_pos(t, b->period, b->phase, range);
		fill_rect(fb, b->cur_pos, 260, b->width,
			  fb->height - 260, b->color);
	} else {
		range = (int)fb->height - 260 - b->height;
		b->cur_pos = 260 + triangle_pos(t, b->period, b->phase, range);
		fill_rect(fb, 0, b->cur_pos, fb->width, b->height, b->color);
	}
}

int main(int argc, char **argv)
{
	struct framebuffer fb;
	struct moving_bar bars[] = {
		{ 1, 26, 0, 1.8, 0.00, 0x00ffff, -1, -1 },
		{ 1, 18, 0, 1.3, 0.35, 0xff00ff, -1, -1 },
		{ 1, 12, 0, 0.9, 0.70, 0xffff00, -1, -1 },
		{ 0, 0, 16, 1.5, 0.15, 0xff8000, -1, -1 },
	};
	const unsigned int cycle_rates[] = { 100, 60, 90 };
	unsigned int cycle_idx = 0;
	int card = -1, card_idx = -1;
	int cycle = 0;
	int fixed_rate = 0;
	double seconds = 0;
	double start, last_cycle, last_fps_time, rate_read_time = 0;
	char refresh_path[128];
	int target_hz = 0, measured_fps = 0, frames = 0;
	int text_fps = -1, text_hz = -1;
	int original_hz = 0;
	int rate_changed = 0;
	unsigned int i;

	setvbuf(stdout, NULL, _IOLBF, 0);

	for (i = 1; i < (unsigned int)argc; i++) {
		if (!strcmp(argv[i], "--cycle")) {
			cycle = 1;
		} else if (!strcmp(argv[i], "--rate") && i + 1 < (unsigned int)argc) {
			fixed_rate = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--seconds") && i + 1 < (unsigned int)argc) {
			seconds = atof(argv[++i]);
		} else {
			fprintf(stderr,
				"usage: %s [--cycle] [--rate N] [--seconds N]\n",
				argv[0]);
			return 2;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	if (fb_open(&fb)) {
		fprintf(stderr, "cannot open framebuffer\n");
		return 1;
	}
	printf("fb0: %ux%u, %u bpp, stride %u\n", fb.width, fb.height,
	       fb.bpp, fb.stride);

	card = find_drm_card(&card_idx);
	if (card < 0) {
		fprintf(stderr, "no DRM card with a CRTC found\n");
		return 1;
	}
	snprintf(refresh_path, sizeof(refresh_path),
		 "/sys/class/drm/card%d/device/refresh_rate", card_idx);
	original_hz = read_refresh_rate(refresh_path);
	printf("using /dev/dri/card%d, refresh path %s (currently %d Hz)\n",
	       card_idx, refresh_path, original_hz);

	/* Unblank fbcon and fill the static background. */
	{
		int bfd = open("/sys/class/graphics/fb0/blank", O_WRONLY);
		if (bfd >= 0) {
			ssize_t wr = write(bfd, "0\n", 2);
			(void)wr;
			close(bfd);
		}
	}
	fill_bg_rect(&fb, 0, 0, fb.width, fb.height);

	if (cycle) {
		cycle_idx = 0;
		target_hz = cycle_rates[cycle_idx];
		set_refresh_rate(refresh_path, target_hz);
		rate_changed = 1;
	} else {
		if (fixed_rate > 0) {
			target_hz = fixed_rate;
			set_refresh_rate(refresh_path, target_hz);
			rate_changed = 1;
		} else {
			target_hz = original_hz;
		}
	}

	start = now_sec();
	last_cycle = start;
	last_fps_time = start;

	while (!stop_flag) {
		union drm_wait_vblank vblwait = { 0 };
		double t;

		if (seconds > 0 && now_sec() - start >= seconds)
			break;
		if (cycle && now_sec() - last_cycle >= 4.0) {
			cycle_idx = (cycle_idx + 1) %
				    (sizeof(cycle_rates) / sizeof(cycle_rates[0]));
			target_hz = cycle_rates[cycle_idx];
			set_refresh_rate(refresh_path, target_hz);
			last_cycle = now_sec();
			printf("switched target to %d Hz\n", target_hz);
		}

		vblwait.request.type = _DRM_VBLANK_RELATIVE;
		vblwait.request.sequence = 1;
		if (xioctl(card, DRM_IOCTL_WAIT_VBLANK, &vblwait, "WAIT_VBLANK"))
			break;

		t = now_sec();
		if (t - last_fps_time >= 1.0) {
			measured_fps = (int)(frames / (t - last_fps_time) + 0.5);
			frames = 0;
			last_fps_time = t;
		}
		if (t >= rate_read_time) {
			int r = read_refresh_rate(refresh_path);
			if (r > 0)
				target_hz = r;
			rate_read_time = t + 1.0;
		}

		/* draw frame after vblank wake-up */
		for (i = 0; i < sizeof(bars) / sizeof(bars[0]); i++) {
			erase_bar(&fb, &bars[i]);
			draw_bar(&fb, &bars[i], t - start);
		}

		/* On-screen counters */
		if (measured_fps != text_fps || target_hz != text_hz) {
			int ty = 24;
			fill_bg_rect(&fb, 24, 16, 372, 150);
			if (measured_fps > 0) {
				char s1[32];
				snprintf(s1, sizeof(s1), "FPS %3d",
					 measured_fps);
				draw_text(&fb, 36, ty, 7, s1, 0xffffff);
			}
			{
				char s2[32];
				snprintf(s2, sizeof(s2), "HZ  %3d", target_hz);
				draw_text(&fb, 36, ty + 76, 7, s2, 0x00ff80);
			}
			text_fps = measured_fps;
			text_hz = target_hz;
		}

		frames++;
	}

	if (rate_changed && original_hz > 0)
		set_refresh_rate(refresh_path, original_hz);
	printf("stopped after %.1f s, last measured %d FPS, target %d Hz\n",
	       now_sec() - start, measured_fps, target_hz);
	munmap(fb.pix, fb.size);
	close(fb.fd);
	close(card);
	return 0;
}
