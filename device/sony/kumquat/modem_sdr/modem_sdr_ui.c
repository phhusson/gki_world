/*
 * modem_sdr_ui.c - Fullscreen Wayland (wl_shm + xdg-shell + touch) live UI
 *                  for the Sony Xperia U (480x854) U8500 Cellular Modem SDR.
 *
 * Self-contained pure C11: speaks the Wayland Unix socket wire protocol
 * directly (zero external Wayland/Cairo/FreeType runtime dependencies),
 * renders anti-aliased DejaVu typography via font_atlas.h, and drives
 * /usr/local/bin/modem_sdr in a background worker thread to display:
 *   - Live Band 1/n1 (2110-2170 MHz) & Band 8/n8 (925-960 MHz) RF spectra
 *   - Animated scan cursor & pinned carrier markers above detected towers
 *   - Live neighbor antenna cards: 5G NR (DSS / NSA or SA), 4G LTE (PCI,
 *     EARFCN, RSSI, CFO, SSS σ), and non-OFDM 3G UMTS/2G Band 8 carriers
 *   - Interactive touchscreen filter & rescan controls
 *
 * Build (static ARMv7):
 *   arm-linux-gnueabihf-gcc -O3 -static -Wall -Wextra -o modem_sdr_ui modem_sdr_ui.c -lm -lpthread
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/stat.h>

#include "font_atlas.h"

#define WIN_W 480
#define WIN_H 854

/* =========================================================================
 * ARGB8888 Software Renderer (Anti-aliased SDF shapes + DejaVu Alpha Fonts)
 * ========================================================================= */

static inline uint32_t rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

static inline void blend_px(uint32_t *dst, uint32_t col, uint8_t alpha)
{
	if (alpha == 0) return;
	if (alpha == 255) { *dst = 0xFF000000u | (col & 0x00FFFFFFu); return; }
	uint32_t d = *dst;
	uint32_t sr = (col >> 16) & 0xFF, sg = (col >> 8) & 0xFF, sb = col & 0xFF;
	uint32_t dr = (d   >> 16) & 0xFF, dg = (d   >> 8) & 0xFF, db = d   & 0xFF;
	uint32_t ia = 255 - alpha;
	uint32_t r = (sr * alpha + dr * ia + 127) / 255;
	uint32_t g = (sg * alpha + dg * ia + 127) / 255;
	uint32_t b = (sb * alpha + db * ia + 127) / 255;
	*dst = 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void fill_rect(uint32_t *fb, int x, int y, int w, int h, uint32_t col, uint8_t alpha)
{
	int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
	int x1 = x + w > WIN_W ? WIN_W : x + w;
	int y1 = y + h > WIN_H ? WIN_H : y + h;
	for (int py = y0; py < y1; py++) {
		uint32_t *row = fb + py * WIN_W;
		for (int px = x0; px < x1; px++)
			blend_px(&row[px], col, alpha);
	}
}

static void fill_vgrad(uint32_t *fb, int x, int y, int w, int h,
		       uint32_t col, uint8_t a_top, uint8_t a_bot)
{
	if (h <= 0) return;
	int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
	int x1 = x + w > WIN_W ? WIN_W : x + w;
	int y1 = y + h > WIN_H ? WIN_H : y + h;
	for (int py = y0; py < y1; py++) {
		float t = (float)(py - y) / (float)h;
		int a = (int)(a_top + t * (a_bot - a_top));
		if (a < 0) a = 0;
		if (a > 255) a = 255;
		uint32_t *row = fb + py * WIN_W;
		for (int px = x0; px < x1; px++)
			blend_px(&row[px], col, (uint8_t)a);
	}
}

/* Anti-aliased SDF rounded rectangle with optional 1px border */
static void draw_rrect(uint32_t *fb, int x, int y, int w, int h, float r,
		       uint32_t fill_col, uint8_t fill_a,
		       uint32_t border_col, uint8_t border_a)
{
	int x0 = x - 1 < 0 ? 0 : x - 1;
	int y0 = y - 1 < 0 ? 0 : y - 1;
	int x1 = x + w + 1 > WIN_W ? WIN_W : x + w + 1;
	int y1 = y + h + 1 > WIN_H ? WIN_H : y + h + 1;
	float cx = x + w * 0.5f, cy = y + h * 0.5f;
	float hx = w * 0.5f - r, hy = h * 0.5f - r;

	for (int py = y0; py < y1; py++) {
		uint32_t *row = fb + py * WIN_W;
		float dy = fabsf((py + 0.5f) - cy) - hy;
		for (int px = x0; px < x1; px++) {
			float dx = fabsf((px + 0.5f) - cx) - hx;
			float ox = dx > 0.0f ? dx : 0.0f;
			float oy = dy > 0.0f ? dy : 0.0f;
			float inside = fminf(fmaxf(dx, dy), 0.0f);
			float dist = sqrtf(ox * ox + oy * oy) + inside - r;
			if (dist < 0.8f) {
				float cov = fminf(fmaxf(0.5f - dist, 0.0f), 1.0f);
				if (fill_a > 0)
					blend_px(&row[px], fill_col, (uint8_t)(cov * fill_a));
				if (border_a > 0 && dist > -1.5f) {
					float bcov = fminf(fmaxf(1.0f - fabsf(dist + 0.5f), 0.0f), 1.0f);
					blend_px(&row[px], border_col, (uint8_t)(bcov * border_a));
				}
			}
		}
	}
}

static void draw_circle(uint32_t *fb, float cx, float cy, float r, uint32_t col, uint8_t alpha)
{
	int x0 = (int)floorf(cx - r - 1), y0 = (int)floorf(cy - r - 1);
	int x1 = (int)ceilf(cx + r + 1),  y1 = (int)ceilf(cy + r + 1);
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > WIN_W) x1 = WIN_W;
	if (y1 > WIN_H) y1 = WIN_H;
	for (int py = y0; py < y1; py++) {
		uint32_t *row = fb + py * WIN_W;
		float dy = py + 0.5f - cy;
		for (int px = x0; px < x1; px++) {
			float dx = px + 0.5f - cx;
			float d = sqrtf(dx*dx + dy*dy) - r;
			if (d < 0.8f) {
				float cov = fminf(fmaxf(0.5f - d, 0.0f), 1.0f);
				blend_px(&row[px], col, (uint8_t)(cov * alpha));
			}
		}
	}
}

/* Anti-aliased thick line segment (distance to segment) */
static void draw_line_aa(uint32_t *fb, float x0, float y0, float x1, float y1,
			 float thick, uint32_t col, uint8_t alpha)
{
	float minx = fminf(x0, x1) - thick - 1.5f;
	float maxx = fmaxf(x0, x1) + thick + 1.5f;
	float miny = fminf(y0, y1) - thick - 1.5f;
	float maxy = fmaxf(y0, y1) + thick + 1.5f;
	int ix0 = (int)floorf(minx), ix1 = (int)ceilf(maxx);
	int iy0 = (int)floorf(miny), iy1 = (int)ceilf(maxy);
	if (ix0 < 0) ix0 = 0;
	if (iy0 < 0) iy0 = 0;
	if (ix1 > WIN_W) ix1 = WIN_W;
	if (iy1 > WIN_H) iy1 = WIN_H;

	float vx = x1 - x0, vy = y1 - y0;
	float len2 = vx*vx + vy*vy;
	float hr = thick * 0.5f;

	for (int py = iy0; py < iy1; py++) {
		uint32_t *row = fb + py * WIN_W;
		float fy = py + 0.5f;
		for (int px = ix0; px < ix1; px++) {
			float fx = px + 0.5f;
			float t = (len2 > 1e-6f) ? ((fx - x0)*vx + (fy - y0)*vy) / len2 : 0.0f;
			if (t < 0.0f) t = 0.0f;
			if (t > 1.0f) t = 1.0f;
			float dx = fx - (x0 + t * vx);
			float dy = fy - (y0 + t * vy);
			float d = sqrtf(dx*dx + dy*dy) - hr;
			if (d < 0.8f) {
				float cov = fminf(fmaxf(0.5f - d, 0.0f), 1.0f);
				blend_px(&row[px], col, (uint8_t)(cov * alpha));
			}
		}
	}
}

static int text_width(const font_t *f, const char *s)
{
	int w = 0;
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c >= 32 && c <= 126) w += f->glyphs[c - 32].advance;
	}
	return w;
}

static void draw_text(uint32_t *fb, const font_t *f, int x, int y,
		      uint32_t col, const char *s)
{
	int cx = x;
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c < 32 || c > 126) continue;
		const glyph_t *g = &f->glyphs[c - 32];
		if (g->w > 0 && g->h > 0) {
			const uint8_t *bm = g_font_bitmap + g->offset;
			int gx0 = cx + g->xoff;
			int gy0 = y + g->yoff;
			for (int row = 0; row < g->h; row++) {
				int py = gy0 + row;
				if (py < 0 || py >= WIN_H) continue;
				uint32_t *dst = fb + py * WIN_W;
				const uint8_t *src = bm + row * g->w;
				for (int col_i = 0; col_i < g->w; col_i++) {
					int px = gx0 + col_i;
					if (px < 0 || px >= WIN_W) continue;
					uint8_t a = src[col_i];
					if (a) blend_px(&dst[px], col, a);
				}
			}
		}
		cx += g->advance;
	}
}

static void draw_text_right(uint32_t *fb, const font_t *f, int right_x, int y,
			    uint32_t col, const char *s)
{
	draw_text(fb, f, right_x - text_width(f, s), y, col, s);
}

static void draw_text_center(uint32_t *fb, const font_t *f, int cx, int y,
			     uint32_t col, const char *s)
{
	draw_text(fb, f, cx - text_width(f, s) / 2, y, col, s);
}

/* =========================================================================
 * Live Cellular Scanner State (Shared between Scanner Thread & UI Thread)
 * ========================================================================= */

#define B1_NBINS 56  /* 2112.4 .. 2167.4 MHz, 1 MHz step */
#define B8_NBINS 31  /* 927.4  .. 957.4  MHz, 1 MHz step */
#define MAX_UI_CELLS 32

typedef enum {
	UI_RAT_NR   = 0,
	UI_RAT_LTE  = 1,
	UI_RAT_UMTS = 2
} ui_rat_t;

typedef struct {
	ui_rat_t rat;
	int band;       /* 1 or 8 */
	double freq_mhz;
	int chan;       /* EARFCN, GSCN, or UARFCN */
	float rssi_dbm;
	int pci;        /* >=0 if decoded, -1 otherwise */
	int nid2;       /* 0..2 or -1 */
	float cfo_khz;
	float best_rho;
	float best_cp;
	float best_z;
	int hits;
	int sss_hits;
	int is_dss;     /* 1 if co-channel 4G+5G DSS partner detected */
} ui_cell_t;

typedef struct {
	pthread_mutex_t mtx;
	int dirty;

	/* RF sweep spectra */
	float b1_freq[B1_NBINS], b1_rssi[B1_NBINS];
	int b1_valid[B1_NBINS];
	float b8_freq[B8_NBINS], b8_rssi[B8_NBINS];
	int b8_valid[B8_NBINS];

	/* Live scan progress */
	int scanning;      /* 0=idle, 1=sweeping, 2=decoding */
	int scan_band;     /* 1 or 8 */
	float scan_freq;   /* current LO MHz */
	int scan_step;
	int scan_total;
	int scan_cycle;
	int band_filter;   /* 0=ALL, 1=B1/n1, 2=B8/n8 */
	float learned_ppm;
	int have_ppm;
	char status_msg[96];

	/* Discovered cells */
	ui_cell_t cells[MAX_UI_CELLS];
	int ncells;

	/* Trigger rescan from UI thread */
	int rescan_req;
	pid_t child_pid;
	int quit;
} app_state_t;

static app_state_t g_st;

static void set_lightbar(uint8_t r, uint8_t g, uint8_t b)
{
	/* Optional subtle Xperia U AS3676 RGB lightbar indicator (ignores if absent) */
	const char *paths[3] = {
		"/sys/class/leds/l-key-red/brightness",
		"/sys/class/leds/l-key-green/brightness",
		"/sys/class/leds/l-key-blue/brightness",
	};
	const char *paths2[3] = {
		"/sys/class/leds/m-key-red/brightness",
		"/sys/class/leds/m-key-green/brightness",
		"/sys/class/leds/m-key-blue/brightness",
	};
	const char *paths3[3] = {
		"/sys/class/leds/r-key-red/brightness",
		"/sys/class/leds/r-key-green/brightness",
		"/sys/class/leds/r-key-blue/brightness",
	};
	uint8_t vals[3] = { r, g, b };
	for (int i = 0; i < 3; i++) {
		char buf[16];
		int len = snprintf(buf, sizeof(buf), "%u\n", vals[i]);
		const char *ps[3] = { paths[i], paths2[i], paths3[i] };
		for (int j = 0; j < 3; j++) {
			int fd = open(ps[j], O_WRONLY);
			if (fd >= 0) {
				ssize_t _w = write(fd, buf, (size_t)len);
				(void)_w;
				close(fd);
			}
		}
	}
}

static float lookup_spectrum_rssi(int band, double freq_mhz)
{
	float best_d = 999.0f, best_r = -85.0f;
	if (band == 1) {
		for (int i = 0; i < B1_NBINS; i++) {
			if (!g_st.b1_valid[i]) continue;
			float d = fabsf(g_st.b1_freq[i] - (float)freq_mhz);
			if (d < best_d) { best_d = d; best_r = g_st.b1_rssi[i]; }
		}
	} else {
		for (int i = 0; i < B8_NBINS; i++) {
			if (!g_st.b8_valid[i]) continue;
			float d = fabsf(g_st.b8_freq[i] - (float)freq_mhz);
			if (d < best_d) { best_d = d; best_r = g_st.b8_rssi[i]; }
		}
	}
	return best_r;
}

static void update_dss_flags_locked(void)
{
	for (int i = 0; i < g_st.ncells; i++) g_st.cells[i].is_dss = 0;
	for (int i = 0; i < g_st.ncells; i++) {
		if (g_st.cells[i].rat != UI_RAT_NR) continue;
		for (int j = 0; j < g_st.ncells; j++) {
			if (g_st.cells[j].rat == UI_RAT_LTE &&
			    g_st.cells[j].band == g_st.cells[i].band &&
			    fabs(g_st.cells[j].freq_mhz - g_st.cells[i].freq_mhz) < 4.0) {
				g_st.cells[i].is_dss = 1;
				g_st.cells[j].is_dss = 1;
			}
		}
	}
}

static void upsert_cell_locked(ui_rat_t rat, int band, double freq_mhz, int chan,
			       int nid2, int pci, float rssi, float cfo,
			       float rho, float cp, float zscore, int is_sss)
{
	int max_dc = (rat == UI_RAT_NR) ? 0 : 1;
	ui_cell_t *c = NULL;
	for (int i = 0; i < g_st.ncells; i++) {
		ui_cell_t *cand = &g_st.cells[i];
		if (cand->rat == rat && cand->band == band && abs(cand->chan - chan) <= max_dc &&
		    (cand->nid2 == nid2 || nid2 < 0 || cand->nid2 < 0)) {
			c = cand;
			break;
		}
	}
	if (!c) {
		if (g_st.ncells >= MAX_UI_CELLS) return;
		c = &g_st.cells[g_st.ncells++];
		memset(c, 0, sizeof(*c));
		c->rat = rat;
		c->band = band;
		c->freq_mhz = freq_mhz;
		c->chan = chan;
		c->nid2 = nid2;
		c->pci = -1;
		c->rssi_dbm = rssi > -200.0f ? rssi : lookup_spectrum_rssi(band, freq_mhz);
	}
	c->hits++;
	if (rho > c->best_rho) {
		c->best_rho = rho;
		c->cfo_khz = cfo;
		c->freq_mhz = freq_mhz;
		c->chan = chan;
	}
	if (cp > c->best_cp) c->best_cp = cp;
	if (rssi > -200.0f && rssi > c->rssi_dbm) c->rssi_dbm = rssi;
	if (pci >= 0 && is_sss && zscore >= 3.8f) {
		if (c->pci < 0 || zscore > c->best_z) {
			c->pci = pci;
			c->best_z = zscore;
		}
		if (c->pci == pci) c->sss_hits++;
	}
	if (rat == UI_RAT_LTE && rho > 0.55f && cp > 0.85f && fabs(cfo) < 20.0) {
		g_st.learned_ppm = (float)((cfo / freq_mhz) * 1000.0);
		g_st.have_ppm = 1;
	}
	update_dss_flags_locked();
	g_st.dirty = 1;
}

static void run_modem_cmd(const char *const argv[], int is_sweep)
{
	int pfd[2];
	if (pipe(pfd) < 0) return;
	pid_t pid = fork();
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[1]);
		execv(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(pfd[1]);
	pthread_mutex_lock(&g_st.mtx);
	g_st.child_pid = pid;
	pthread_mutex_unlock(&g_st.mtx);

	FILE *fp = fdopen(pfd[0], "r");
	char line[512];
	float cur_rssi = -80.0f;
	int cur_band = 1;

	while (fp && fgets(line, sizeof(line), fp)) {
		pthread_mutex_lock(&g_st.mtx);
		if (g_st.quit || g_st.rescan_req) {
			pthread_mutex_unlock(&g_st.mtx);
			break;
		}

		if (is_sweep) {
			unsigned u = 0;
			float freq = 0, rssi = -110;
			if (sscanf(line, "B1 uarfcn=%u freq=%f MHz rssi=%f dBm", &u, &freq, &rssi) == 3) {
				int idx = (int)llround(freq - 2112.4);
				if (idx >= 0 && idx < B1_NBINS) {
					g_st.b1_freq[idx] = freq;
					g_st.b1_rssi[idx] = rssi;
					g_st.b1_valid[idx] = 1;
				}
				g_st.scan_band = 1;
				g_st.scan_freq = freq;
				g_st.scan_step++;
				snprintf(g_st.status_msg, sizeof(g_st.status_msg),
					 "SWEEP B1  %.1f MHz  (%.0f dBm)", freq, rssi);
				g_st.dirty = 1;
			} else if (sscanf(line, "B8 uarfcn=%u freq=%f MHz rssi=%f dBm", &u, &freq, &rssi) == 3) {
				int idx = (int)llround(freq - 927.4);
				if (idx >= 0 && idx < B8_NBINS) {
					g_st.b8_freq[idx] = freq;
					g_st.b8_rssi[idx] = rssi;
					g_st.b8_valid[idx] = 1;
				}
				g_st.scan_band = 8;
				g_st.scan_freq = freq;
				g_st.scan_step++;
				snprintf(g_st.status_msg, sizeof(g_st.status_msg),
					 "SWEEP B8  %.1f MHz  (%.0f dBm)", freq, rssi);
				g_st.dirty = 1;
			}
		} else {
			int b = 0;
			float flo = 0, rssi = -80;
			if (sscanf(line, "TUNE B%d %f %f", &b, &flo, &rssi) == 3) {
				cur_band = b;
				cur_rssi = rssi;
				g_st.scan_band = b;
				g_st.scan_freq = flo;
				g_st.scan_step++;
				snprintf(g_st.status_msg, sizeof(g_st.status_msg),
					 "SCAN %s%d  %.1f MHz  (%.0f dBm)",
					 b == 1 ? "B1/n" : "B8/n", b, flo, rssi);
				g_st.dirty = 1;
			} else if (strstr(line, "[LTE]")) {
				int snap, earfcn, n2, pos, ns = 0, pci = -1, sf = 0;
				float rho, cp, cfo, z = 0;
				double fc = 0;
				if (sscanf(line,
					   " [LTE] snap=%d rho=%f CP=%f fc=%lf MHz (EARFCN %d, cfo=%f kHz) N2=%d pos=%d",
					   &snap, &rho, &cp, &fc, &earfcn, &cfo, &n2, &pos) == 8) {
					const char *sss = strstr(line, "SSS(");
					int has_sss = 0;
					if (sss && sscanf(sss, "SSS(%ds): PCI=%d sf=%d z=%f", &ns, &pci, &sf, &z) == 4)
						has_sss = 1;
					double fnom = floor(fc * 10.0 + 0.5) / 10.0;
					int band = (fnom > 1500.0) ? 1 : 8;
					upsert_cell_locked(UI_RAT_LTE, band, fnom, earfcn, n2, pci,
							   lookup_spectrum_rssi(band, fnom),
							   cfo, rho, cp, z, has_sss);
				}
			} else if (strstr(line, "[5G NR PSS]")) {
				int snap, gscn, n2, pos;
				float rho, cp, cfo;
				double fm = 0;
				if (sscanf(line,
					   " [5G NR PSS] snap=%d rho=%f CP=%f GSCN=%d (%lf MHz, cfo=%f kHz) N2=%d pos=%d",
					   &snap, &rho, &cp, &gscn, &fm, &cfo, &n2, &pos) == 8) {
					int band = (fm > 1500.0) ? 1 : 8;
					upsert_cell_locked(UI_RAT_NR, band, fm, gscn, n2, -1,
							   lookup_spectrum_rssi(band, fm),
							   cfo, rho, cp, 0.0f, 0);
					set_lightbar(40, 8, 60); /* subtle violet flash on 5G NR lock */
				}
			} else if (strstr(line, "Window B")) {
				int b2 = 0, hi = 0, tot = 160, uhits = 0;
				float flo2 = 0, r2 = -99, mcp = 0, umax = 0;
				if (sscanf(line,
					   " Window B%d LO=%f MHz (RSSI=%f dBm): OFDM_CP mean=%f high(>0.7)=%d/%d, UMTS_PSCH hits=%d(max=%f)",
					   &b2, &flo2, &r2, &mcp, &hi, &tot, &uhits, &umax) == 8) {
					/* Flag strong non-OFDM Band 8 carriers (3G UMTS / 2G) */
					if (b2 == 8 && hi * 15 < tot && r2 > -75.0f) {
						/* Group near 930 MHz or 955 MHz */
						double fsnap = (flo2 < 936.0f) ? 930.0 : (flo2 > 951.0f ? 955.0 : flo2);
						int uarfcn = (int)llround((fsnap - 340.0) * 5.0);
						upsert_cell_locked(UI_RAT_UMTS, 8, fsnap, uarfcn, -1, -1,
								   r2, 0.0f, 0.0f, mcp, 0.0f, 0);
					}
					(void)cur_band;
					(void)cur_rssi;
				}
			}
		}
		pthread_mutex_unlock(&g_st.mtx);
	}

	if (fp) fclose(fp);
	pthread_mutex_lock(&g_st.mtx);
	if (g_st.child_pid == pid) g_st.child_pid = 0;
	pthread_mutex_unlock(&g_st.mtx);
	if (g_st.quit || g_st.rescan_req) kill(pid, SIGTERM);
	waitpid(pid, NULL, 0);
}

static void *scanner_thread(void *arg)
{
	(void)arg;
	while (1) {
		pthread_mutex_lock(&g_st.mtx);
		if (g_st.quit) { pthread_mutex_unlock(&g_st.mtx); break; }
		int mode = g_st.band_filter;
		g_st.rescan_req = 0;
		g_st.scanning = 1;
		g_st.scan_step = 0;
		g_st.scan_total = B1_NBINS + B8_NBINS;
		g_st.scan_cycle++;
		snprintf(g_st.status_msg, sizeof(g_st.status_msg), "SWEEPING RF SPECTRUM...");
		g_st.dirty = 1;
		pthread_mutex_unlock(&g_st.mtx);

		set_lightbar(0, 28, 42); /* subtle cyan during sweep */

		/* Phase 1: Fast 3-second RSSI sweep for live spectrum graphs */
		const char *sw_argv[] = { "/usr/local/bin/modem_sdr", "sweep", NULL };
		run_modem_cmd(sw_argv, 1);

		pthread_mutex_lock(&g_st.mtx);
		if (g_st.quit) { pthread_mutex_unlock(&g_st.mtx); break; }
		if (g_st.rescan_req) { pthread_mutex_unlock(&g_st.mtx); continue; }
		g_st.scanning = 2;
		g_st.scan_step = 0;
		g_st.scan_total = (mode == 1) ? 18 : (mode == 2 ? 10 : 28);
		snprintf(g_st.status_msg, sizeof(g_st.status_msg), "DECODING 4G LTE / 5G NR...");
		g_st.dirty = 1;
		pthread_mutex_unlock(&g_st.mtx);

		/* Phase 2: Live 9.6 MS/s LTE + 5G NR + UMTS decode */
		const char *sc_argv[8];
		int k = 0;
		sc_argv[k++] = "/usr/local/bin/modem_sdr";
		sc_argv[k++] = "scan";
		if (mode == 1) sc_argv[k++] = "--b1";
		else if (mode == 2) sc_argv[k++] = "--b8";
		sc_argv[k++] = "--snaps";
		sc_argv[k++] = "160";
		sc_argv[k] = NULL;
		run_modem_cmd(sc_argv, 0);

		pthread_mutex_lock(&g_st.mtx);
		g_st.scanning = 0;
		int has_nr = 0;
		for (int i = 0; i < g_st.ncells; i++)
			if (g_st.cells[i].rat == UI_RAT_NR) has_nr = 1;
		snprintf(g_st.status_msg, sizeof(g_st.status_msg),
			 "SCAN COMPLETE  |  TAP RESCAN");
		g_st.dirty = 1;
		pthread_mutex_unlock(&g_st.mtx);

		if (has_nr) set_lightbar(24, 6, 40);
		else        set_lightbar(0, 26, 18);

		/* Idle until user taps RESCAN or switches band filter */
		while (1) {
			pthread_mutex_lock(&g_st.mtx);
			int q = g_st.quit, r = g_st.rescan_req;
			pthread_mutex_unlock(&g_st.mtx);
			if (q || r) break;
			usleep(50000);
		}
	}
	set_lightbar(0, 0, 0);
	return NULL;
}

/* =========================================================================
 * UI Rendering (480 x 854 Portrait Instrument Display)
 * ========================================================================= */

static void draw_spectrum_card(uint32_t *fb, int y, const char *title,
			       int band, float fmin, float fmax,
			       const float *freqs, const float *rssis, const int *valids, int nbins,
			       uint32_t line_col, uint32_t fill_col,
			       int scan_active, float scan_freq,
			       const ui_cell_t *cells, int ncells)
{
	const int cx = 12, cw = WIN_W - 24, ch = 120;
	draw_rrect(fb, cx, y, cw, ch, 12.0f, 0x111827, 255, 0x22304A, 255);

	/* Card title & peak RSSI */
	draw_text(fb, &g_font_mono, cx + 12, y + 8, 0x94A3B8, title);
	float peak = -120.0f;
	for (int i = 0; i < nbins; i++)
		if (valids[i] && rssis[i] > peak) peak = rssis[i];
	if (peak > -115.0f) {
		char pk[32];
		snprintf(pk, sizeof(pk), "PEAK %.1f dBm", peak);
		draw_text_right(fb, &g_font_mono, cx + cw - 12, y + 8, line_col, pk);
	} else {
		draw_text_right(fb, &g_font_mono, cx + cw - 12, y + 8, 0x475569, "WAITING...");
	}

	/* Plot area */
	const int px0 = cx + 34, py0 = y + 26, pw = cw - 46, ph = 72;
	const float db_top = -50.0f, db_bot = -105.0f;

	/* Horizontal dBm grid lines (-60, -80, -100) */
	const int grids[3] = { -60, -80, -100 };
	for (int g = 0; g < 3; g++) {
		float t = (db_top - (float)grids[g]) / (db_top - db_bot);
		int gy = py0 + (int)(t * ph);
		fill_rect(fb, px0, gy, pw, 1, 0x1E293B, 220);
		char lbl[8];
		snprintf(lbl, sizeof(lbl), "%d", grids[g]);
		draw_text_right(fb, &g_font_mono, px0 - 4, gy - 6, 0x475569, lbl);
	}

	/* Vertical frequency grid lines + labels */
	if (band == 1) {
		const int fl[5] = { 2110, 2125, 2140, 2155, 2170 };
		for (int i = 0; i < 5; i++) {
			int gx = px0 + (int)((fl[i] - fmin) / (fmax - fmin) * pw);
			fill_rect(fb, gx, py0, 1, ph, 0x1E293B, 140);
			char lbl[12];
			snprintf(lbl, sizeof(lbl), "%d", fl[i]);
			int tx = gx;
			if (i == 0) draw_text(fb, &g_font_mono, tx, py0 + ph + 4, 0x64748B, lbl);
			else if (i == 4) draw_text_right(fb, &g_font_mono, tx, py0 + ph + 4, 0x64748B, lbl);
			else draw_text_center(fb, &g_font_mono, tx, py0 + ph + 4, 0x64748B, lbl);
		}
	} else {
		const int fl[4] = { 925, 935, 945, 960 };
		for (int i = 0; i < 4; i++) {
			int gx = px0 + (int)((fl[i] - fmin) / (fmax - fmin) * pw);
			fill_rect(fb, gx, py0, 1, ph, 0x1E293B, 140);
			char lbl[12];
			snprintf(lbl, sizeof(lbl), "%d", fl[i]);
			if (i == 0) draw_text(fb, &g_font_mono, gx, py0 + ph + 4, 0x64748B, lbl);
			else if (i == 3) draw_text_right(fb, &g_font_mono, gx, py0 + ph + 4, 0x64748B, lbl);
			else draw_text_center(fb, &g_font_mono, gx, py0 + ph + 4, 0x64748B, lbl);
		}
	}

	/* Spectrum filled area + crisp anti-aliased polyline */
	float pts_x[B1_NBINS], pts_y[B1_NBINS];
	int npts = 0;
	for (int i = 0; i < nbins; i++) {
		if (!valids[i]) continue;
		float fx = px0 + (freqs[i] - fmin) / (fmax - fmin) * pw;
		float db = rssis[i];
		if (db > db_top) db = db_top;
		if (db < db_bot) db = db_bot;
		float fy = py0 + (db_top - db) / (db_top - db_bot) * ph;
		pts_x[npts] = fx;
		pts_y[npts] = fy;
		npts++;
	}
	if (npts >= 2) {
		for (int i = 0; i < npts - 1; i++) {
			int ix0 = (int)floorf(pts_x[i]);
			int ix1 = (int)ceilf(pts_x[i + 1]);
			if (ix0 < px0) ix0 = px0;
			if (ix1 > px0 + pw) ix1 = px0 + pw;
			float span = pts_x[i + 1] - pts_x[i];
			for (int x = ix0; x < ix1; x++) {
				float t = (span > 1e-4f) ? (x - pts_x[i]) / span : 0.0f;
				if (t < 0.0f) t = 0.0f;
				if (t > 1.0f) t = 1.0f;
				int top_y = (int)(pts_y[i] + t * (pts_y[i + 1] - pts_y[i]));
				fill_vgrad(fb, x, top_y, 1, (py0 + ph) - top_y, fill_col, 105, 10);
			}
		}
		for (int i = 0; i < npts - 1; i++) {
			draw_line_aa(fb, pts_x[i], pts_y[i], pts_x[i + 1], pts_y[i + 1],
				     2.0f, line_col, 255);
		}
	}

	/* Pinned detected-cell markers along the top of the spectrum */
	for (int i = 0; i < ncells; i++) {
		if (cells[i].band != band) continue;
		float mx = px0 + ((float)cells[i].freq_mhz - fmin) / (fmax - fmin) * pw;
		if (mx < px0 + 2 || mx > px0 + pw - 2) continue;
		uint32_t mc = (cells[i].rat == UI_RAT_NR) ? 0xC084FC
			    : (cells[i].rat == UI_RAT_LTE) ? 0x38BDF8 : 0xFBBF24;
		fill_rect(fb, (int)mx, py0, 2, ph, mc, 90);
		draw_circle(fb, mx + 0.5f, (float)(py0 + 5), 3.5f, mc, 255);
		char tag[16];
		if (cells[i].rat == UI_RAT_NR) snprintf(tag, sizeof(tag), "5G");
		else if (cells[i].pci >= 0) snprintf(tag, sizeof(tag), "%d", cells[i].pci);
		else if (cells[i].rat == UI_RAT_UMTS) snprintf(tag, sizeof(tag), "3G");
		else snprintf(tag, sizeof(tag), "L%d", cells[i].nid2);
		int ty = (cells[i].rat == UI_RAT_NR) ? (py0 + 13) : (py0 + 2);
		int tx = (int)mx + 5;
		if (tx + text_width(&g_font_mono, tag) > px0 + pw)
			tx = (int)mx - 5 - text_width(&g_font_mono, tag);
		draw_text(fb, &g_font_mono, tx, ty, mc, tag);
	}

	/* Live sweeping scan cursor */
	if (scan_active && scan_freq >= fmin && scan_freq <= fmax) {
		int sx = px0 + (int)((scan_freq - fmin) / (fmax - fmin) * pw);
		fill_rect(fb, sx - 6, py0, 13, ph, 0xF59E0B, 35);
		fill_rect(fb, sx, py0, 2, ph, 0xFBBF24, 240);
		draw_circle(fb, (float)sx + 1.0f, (float)py0 + 2.0f, 3.5f, 0xFDE047, 255);
	}
}

static void draw_signal_bars(uint32_t *fb, int x, int y, float rssi_dbm)
{
	int level = 1;
	if (rssi_dbm > -65.0f) level = 5;
	else if (rssi_dbm > -72.0f) level = 4;
	else if (rssi_dbm > -79.0f) level = 3;
	else if (rssi_dbm > -87.0f) level = 2;
	uint32_t active_col = (level >= 4) ? 0x34D399 : (level >= 3 ? 0x38BDF8 : 0xFBBF24);
	for (int b = 0; b < 5; b++) {
		int bh = 5 + b * 3;
		int bx = x + b * 6;
		int by = y + (17 - bh);
		draw_rrect(fb, bx, by, 4, bh, 1.5f,
			   (b < level) ? active_col : 0x1E293B, 255, 0, 0);
	}
}

static int cmp_cells(const void *a, const void *b)
{
	const ui_cell_t *ca = (const ui_cell_t *)a;
	const ui_cell_t *cb = (const ui_cell_t *)b;
	/* Sort: 5G NR first, then 4G LTE by strongest RSSI, then 3G/2G */
	if (ca->rat != cb->rat) return (int)ca->rat - (int)cb->rat;
	if (ca->band != cb->band) return ca->band - cb->band;
	return (ca->freq_mhz < cb->freq_mhz) ? -1 : (ca->freq_mhz > cb->freq_mhz ? 1 : 0);
}

static void render_frame(uint32_t *fb, double now_s)
{
	/* Snapshot state under mutex */
	app_state_t st;
	pthread_mutex_lock(&g_st.mtx);
	memcpy(&st, &g_st, sizeof(st));
	g_st.dirty = 0;
	pthread_mutex_unlock(&g_st.mtx);

	/* Background */
	fill_rect(fb, 0, 0, WIN_W, WIN_H, 0x0A0F1A, 255);

	/* ================= Header (y = 0..64) ================= */
	fill_rect(fb, 0, 0, WIN_W, 64, 0x0F172A, 255);
	fill_rect(fb, 0, 63, WIN_W, 1, 0x1E293B, 255);

	draw_text(fb, &g_font_title, 14, 12, 0xF8FAFC, "U8500 CELLULAR SDR");
	char sub[64];
	if (st.have_ppm)
		snprintf(sub, sizeof(sub), "9.6 MS/s RX-ONLY  |  TCXO %+.1f ppm", st.learned_ppm);
	else
		snprintf(sub, sizeof(sub), "9.6 MS/s RX-ONLY  |  LTE / 5G NR / 3G");
	draw_text(fb, &g_font_reg, 14, 38, 0x94A3B8, sub);

	/* Status pill on top right */
	int pill_w = 114, pill_x = WIN_W - 14 - pill_w;
	if (st.scanning) {
		float pulse = 0.5f + 0.5f * sinf((float)(now_s * 6.0));
		draw_rrect(fb, pill_x, 14, pill_w, 28, 14.0f, 0x0C4A6E, 255, 0x38BDF8, 220);
		draw_circle(fb, (float)(pill_x + 14), 28.0f, 4.0f, 0x38BDF8,
			    (uint8_t)(120 + pulse * 135));
		int pct = (st.scan_total > 0) ? (st.scan_step * 100 / st.scan_total) : 0;
		if (pct > 99) pct = 99;
		char ptxt[24];
		snprintf(ptxt, sizeof(ptxt), "%s %d%%", st.scanning == 1 ? "SWP" : "SCN", pct);
		draw_text(fb, &g_font_mono, pill_x + 24, 21, 0xE0F2FE, ptxt);
	} else {
		draw_rrect(fb, pill_x, 14, pill_w, 28, 14.0f, 0x064E3B, 255, 0x34D399, 220);
		draw_circle(fb, (float)(pill_x + 14), 28.0f, 4.0f, 0x34D399, 255);
		draw_text(fb, &g_font_mono, pill_x + 24, 21, 0xD1FAE5, "READY");
	}

	/* ================= Dual Spectrum Cards (y = 70..318) ================= */
	draw_spectrum_card(fb, 70, "BAND 1 / n1  (2110 - 2170 MHz)", 1, 2110.0f, 2170.0f,
			   st.b1_freq, st.b1_rssi, st.b1_valid, B1_NBINS,
			   0x38BDF8, 0x0284C7,
			   st.scanning && st.scan_band == 1, st.scan_freq,
			   st.cells, st.ncells);

	draw_spectrum_card(fb, 198, "BAND 8 / n8  (925 - 960 MHz)", 8, 925.0f, 960.0f,
			   st.b8_freq, st.b8_rssi, st.b8_valid, B8_NBINS,
			   0x34D399, 0x059669,
			   st.scanning && st.scan_band == 8, st.scan_freq,
			   st.cells, st.ncells);

	/* ================= Neighbor Antennas Header (y = 326..354) ================= */
	int n_nr = 0, n_lte = 0, n_umts = 0;
	ui_cell_t sorted[MAX_UI_CELLS];
	int nvis = 0;
	for (int i = 0; i < st.ncells; i++) {
		if (st.band_filter == 1 && st.cells[i].band != 1) continue;
		if (st.band_filter == 2 && st.cells[i].band != 8) continue;
		/* Hide non-OFDM edge hits within 5.5 MHz of a decoded LTE cell on same band */
		if (st.cells[i].rat == UI_RAT_UMTS) {
			int near_lte = 0;
			for (int j = 0; j < st.ncells; j++) {
				if (st.cells[j].rat == UI_RAT_LTE &&
				    st.cells[j].band == st.cells[i].band &&
				    fabs(st.cells[j].freq_mhz - st.cells[i].freq_mhz) < 5.5)
					near_lte = 1;
			}
			if (near_lte) continue;
		}
		sorted[nvis++] = st.cells[i];
		if (st.cells[i].rat == UI_RAT_NR) n_nr++;
		else if (st.cells[i].rat == UI_RAT_LTE) n_lte++;
		else n_umts++;
	}
	qsort(sorted, (size_t)nvis, sizeof(ui_cell_t), cmp_cells);

	draw_text(fb, &g_font_bold, 14, 330, 0xE2E8F0, "NEIGHBOR ANTENNAS");

	/* Live summary pills on right */
	int rx = WIN_W - 14;
	if (n_umts > 0) {
		char t[24]; snprintf(t, sizeof(t), "%d 3G/2G", n_umts);
		int tw = text_width(&g_font_mono, t) + 14;
		rx -= tw;
		draw_rrect(fb, rx, 327, tw, 20, 10.0f, 0x451A03, 255, 0xF59E0B, 200);
		draw_text_center(fb, &g_font_mono, rx + tw/2, 331, 0xFDE68A, t);
		rx -= 6;
	}
	{
		char t[24]; snprintf(t, sizeof(t), "%d LTE", n_lte);
		int tw = text_width(&g_font_mono, t) + 14;
		rx -= tw;
		draw_rrect(fb, rx, 327, tw, 20, 10.0f, 0x0C4A6E, 255, 0x38BDF8, 200);
		draw_text_center(fb, &g_font_mono, rx + tw/2, 331, 0xBAE6FD, t);
		rx -= 6;
	}
	{
		char t[24]; snprintf(t, sizeof(t), "%d 5G NR", n_nr);
		int tw = text_width(&g_font_mono, t) + 14;
		rx -= tw;
		draw_rrect(fb, rx, 327, tw, 20, 10.0f, 0x3B0764, 255, 0xC084FC, 220);
		draw_text_center(fb, &g_font_mono, rx + tw/2, 331, 0xE9D5FF, t);
	}

	/* ================= Antenna Cards (y = 354..774, up to 7 cards x 58px) ================= */
	const int list_y = 354, card_h = 54, card_gap = 6;
	if (nvis == 0) {
		draw_rrect(fb, 12, list_y + 16, WIN_W - 24, 96, 12.0f, 0x111827, 255, 0x1E293B, 255);
		draw_text_center(fb, &g_font_bold, WIN_W / 2, list_y + 42, 0x94A3B8,
				 st.scanning ? st.status_msg : "No cells decoded in selected band");
		draw_text_center(fb, &g_font_reg, WIN_W / 2, list_y + 68, 0x64748B,
				 "Listening @ 9.6 MS/s on B1/n1 & B8/n8...");
	} else {
		int max_show = 7;
		if (nvis < max_show) max_show = nvis;
		for (int i = 0; i < max_show; i++) {
			const ui_cell_t *c = &sorted[i];
			int cy = list_y + i * (card_h + card_gap);

			uint32_t accent = (c->rat == UI_RAT_NR) ? 0xA855F7
					: (c->rat == UI_RAT_LTE) ? 0x0EA5E9 : 0xF59E0B;
			uint32_t badge_bg = (c->rat == UI_RAT_NR) ? 0x3B0764
					  : (c->rat == UI_RAT_LTE) ? 0x082F49 : 0x451A03;
			uint32_t badge_fg = (c->rat == UI_RAT_NR) ? 0xE9D5FF
					  : (c->rat == UI_RAT_LTE) ? 0x7DD3FC : 0xFDE68A;

			draw_rrect(fb, 12, cy, WIN_W - 24, card_h, 10.0f, 0x111827, 255,
				   (c->rat == UI_RAT_NR) ? 0x581C87 : 0x1E293B, 255);
			/* Left color stripe */
			draw_rrect(fb, 12, cy + 4, 4, card_h - 8, 2.0f, accent, 255, 0, 0);

			/* RAT Pill Badge */
			const char *rat_lbl = (c->rat == UI_RAT_NR) ? "5G NR"
					    : (c->rat == UI_RAT_LTE) ? "4G LTE" : "3G/2G";
			draw_rrect(fb, 24, cy + 8, 56, 20, 6.0f, badge_bg, 255, accent, 180);
			draw_text_center(fb, &g_font_mono, 24 + 28, cy + 12, badge_fg, rat_lbl);

			/* Band + DSS sub-badge under RAT pill */
			char btag[16];
			if (c->is_dss)
				snprintf(btag, sizeof(btag), "%s%d DSS", c->rat == UI_RAT_NR ? "n" : "B", c->band);
			else
				snprintf(btag, sizeof(btag), "Band %s%d", c->rat == UI_RAT_NR ? "n" : "", c->band);
			draw_text_center(fb, &g_font_mono, 24 + 28, cy + 33,
					 c->is_dss ? 0xD8B4FE : 0x64748B, btag);

			/* Primary line: Frequency + PCI */
			char line1[64];
			if (c->pci >= 0)
				snprintf(line1, sizeof(line1), "%.2f MHz   PCI %d", c->freq_mhz, c->pci);
			else if (c->rat == UI_RAT_NR)
				snprintf(line1, sizeof(line1), "%.2f MHz   NR N2=%d", c->freq_mhz, c->nid2);
			else if (c->rat == UI_RAT_LTE)
				snprintf(line1, sizeof(line1), "%.2f MHz   N2=%d", c->freq_mhz, c->nid2);
			else
				snprintf(line1, sizeof(line1), "%.1f MHz   Non-OFDM", c->freq_mhz);
			draw_text(fb, &g_font_bold, 90, cy + 8, 0xF8FAFC, line1);

			/* Secondary line: Channel + CFO + Evidence */
			char line2[96];
			if (c->rat == UI_RAT_NR) {
				snprintf(line2, sizeof(line2), "GSCN %d  |  NR-PSS:%d (%.2f)  CP:%.2f  NSA/SA",
					 c->chan, c->hits, c->best_rho, c->best_cp);
			} else if (c->rat == UI_RAT_LTE) {
				if (c->sss_hits > 0)
					snprintf(line2, sizeof(line2), "EARFCN %d  |  PSS:%d (%.2f)  SSS:%.1fs  %+.1fkHz",
						 c->chan, c->hits, c->best_rho, c->best_z, c->cfo_khz);
				else
					snprintf(line2, sizeof(line2), "EARFCN %d  |  PSS:%d (%.2f)  CP:%.2f  %+.1fkHz",
						 c->chan, c->hits, c->best_rho, c->best_cp, c->cfo_khz);
			} else {
				snprintf(line2, sizeof(line2), "UARFCN %d  |  3.84 MHz WCDMA / 2G carrier",
					 c->chan);
			}
			draw_text(fb, &g_font_reg, 90, cy + 31, 0x94A3B8, line2);

			/* Right side: Signal bars + dBm */
			draw_signal_bars(fb, WIN_W - 56, cy + 8, c->rssi_dbm);
			char rtxt[16];
			snprintf(rtxt, sizeof(rtxt), "%.0f dBm", c->rssi_dbm);
			draw_text_right(fb, &g_font_mono, WIN_W - 22, cy + 32, 0xCBD5E1, rtxt);
		}
	}

	/* ================= Live Status Strip (y = 776..796) ================= */
	draw_text(fb, &g_font_mono, 14, 777, 0x64748B, st.status_msg);
	draw_text_right(fb, &g_font_mono, WIN_W - 14, 777, 0x475569, "NSA vs SA: >20ms SIB");

	/* ================= Bottom Interactive Touch Bar (y = 798..846) ================= */
	const int by = 798, bh = 44;
	const char *blabels[4] = { "ALL", "B1 / n1", "B8 / n8", "RESCAN" };
	const int bx[4] = { 12, 114, 224, 338 };
	const int bw[4] = { 94, 102, 106, 130 };
	for (int i = 0; i < 4; i++) {
		int active = (i < 3 && st.band_filter == i);
		uint32_t bg = (i == 3) ? 0x0284C7 : (active ? 0x1E3A5F : 0x111827);
		uint32_t bd = (i == 3) ? 0x38BDF8 : (active ? 0x38BDF8 : 0x1E293B);
		uint32_t fg = (i == 3) ? 0xFFFFFF : (active ? 0xE0F2FE : 0x94A3B8);
		draw_rrect(fb, bx[i], by, bw[i], bh, 10.0f, bg, 255, bd, 230);
		draw_text_center(fb, &g_font_bold, bx[i] + bw[i]/2, by + 13, fg, blabels[i]);
	}
}

static void handle_tap(int x, int y)
{
	if (y < 790) return;
	const int bx[4] = { 12, 114, 224, 338 };
	const int bw[4] = { 94, 102, 106, 130 };
	for (int i = 0; i < 4; i++) {
		if (x >= bx[i] && x <= bx[i] + bw[i]) {
			pthread_mutex_lock(&g_st.mtx);
			if (i < 3) {
				g_st.band_filter = i;
				g_st.dirty = 1;
			} else {
				/* RESCAN */
				g_st.rescan_req = 1;
				if (g_st.child_pid > 0) kill(g_st.child_pid, SIGTERM);
			}
			pthread_mutex_unlock(&g_st.mtx);
			break;
		}
	}
}

/* =========================================================================
 * Minimal Direct Wayland Client (wl_shm + xdg_wm_base + wl_seat touch/ptr)
 * ========================================================================= */

#define ID_DISPLAY 1

typedef struct {
	int fd;
	uint32_t next_id;
	uint32_t id_reg, id_sync, id_comp, id_shm, id_xdg, id_seat;
	uint32_t id_surf, id_xsurf, id_xtop, id_pool, id_buf[2], id_ptr, id_touch;
	uint32_t name_comp, name_shm, name_xdg, name_seat;
	int configured;
	int buf_busy[2];
	int ptr_x, ptr_y;
	uint32_t *pixels[2];
	size_t shm_size;
} wl_ctx_t;

static inline uint32_t wl_alloc_id(wl_ctx_t *wl)
{
	return wl->next_id++;
}

static int wl_send_msg(int fd, uint32_t obj, uint16_t op,
		       const uint32_t *args, int nargs, int pass_fd)
{
	uint32_t buf[64];
	uint16_t size = (uint16_t)(8 + nargs * 4);
	buf[0] = obj;
	buf[1] = ((uint32_t)size << 16) | op;
	for (int i = 0; i < nargs; i++) buf[2 + i] = args[i];

	struct iovec iov = { .iov_base = buf, .iov_len = size };
	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;

	char cbuf[CMSG_SPACE(sizeof(int))];
	if (pass_fd >= 0) {
		msg.msg_control = cbuf;
		msg.msg_controllen = sizeof(cbuf);
		struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cmsg), &pass_fd, sizeof(int));
	}
	return (sendmsg(fd, &msg, MSG_NOSIGNAL) == (ssize_t)size) ? 0 : -1;
}

static int wl_push_str(uint32_t *dst, const char *s)
{
	uint32_t len = (uint32_t)strlen(s) + 1;
	uint32_t words = (len + 3) / 4;
	dst[0] = len;
	memset(&dst[1], 0, words * 4);
	memcpy(&dst[1], s, len);
	return 1 + (int)words;
}

static void wl_bind_global(wl_ctx_t *wl, uint32_t name, const char *iface, uint32_t ver, uint32_t new_id)
{
	uint32_t a[32];
	int n = 0;
	a[n++] = name;
	n += wl_push_str(&a[n], iface);
	a[n++] = ver;
	a[n++] = new_id;
	wl_send_msg(wl->fd, wl->id_reg, 0, a, n, -1);
}

static int wl_connect(void)
{
	const char *rt = getenv("XDG_RUNTIME_DIR");
	const char *dp = getenv("WAYLAND_DISPLAY");
	if (!rt) rt = "/run/weston";
	if (!dp) dp = "wayland-1";
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/%s", rt, dp);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		/* fallback wayland-0 */
		snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/wayland-0", rt);
		if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
			close(fd);
			return -1;
		}
	}
	return fd;
}

static int wl_create_shm(wl_ctx_t *wl)
{
	size_t stride = WIN_W * 4;
	size_t frame_sz = stride * WIN_H;
	wl->shm_size = frame_sz * 2;
	char tmpl[] = "/tmp/modem_sdr_ui_shm_XXXXXX";
	int sfd = mkstemp(tmpl);
	if (sfd < 0) return -1;
	unlink(tmpl);
	if (ftruncate(sfd, (off_t)wl->shm_size) < 0) { close(sfd); return -1; }
	void *p = mmap(NULL, wl->shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
	if (p == MAP_FAILED) { close(sfd); return -1; }
	wl->pixels[0] = (uint32_t *)p;
	wl->pixels[1] = (uint32_t *)((uint8_t *)p + frame_sz);

	wl->id_pool = wl_alloc_id(wl);
	uint32_t pa[2] = { wl->id_pool, (uint32_t)wl->shm_size };
	wl_send_msg(wl->fd, wl->id_shm, 0, pa, 2, sfd);
	close(sfd);

	for (int i = 0; i < 2; i++) {
		wl->id_buf[i] = wl_alloc_id(wl);
		uint32_t ba[6] = {
			wl->id_buf[i],
			(uint32_t)(i * frame_sz),
			WIN_W, WIN_H, (uint32_t)stride,
			1 /* WL_SHM_FORMAT_XRGB8888 */
		};
		wl_send_msg(wl->fd, wl->id_pool, 0, ba, 6, -1);
	}
	return 0;
}

static void wl_dispatch_events(wl_ctx_t *wl, int *sync_done)
{
	static uint8_t rbuf[16384];
	static size_t rlen = 0;

	ssize_t n = recv(wl->fd, rbuf + rlen, sizeof(rbuf) - rlen, MSG_DONTWAIT);
	if (n <= 0) return;
	rlen += (size_t)n;

	size_t off = 0;
	while (off + 8 <= rlen) {
		uint32_t obj, hdr;
		memcpy(&obj, rbuf + off, 4);
		memcpy(&hdr, rbuf + off + 4, 4);
		uint16_t op = (uint16_t)(hdr & 0xFFFF);
		uint16_t sz = (uint16_t)(hdr >> 16);
		if (sz < 8 || off + sz > rlen) break;
		const uint32_t *args = (const uint32_t *)(rbuf + off + 8);

		if (obj == ID_DISPLAY && op == 0) {
			const char *msg = (const char *)&args[3];
			fprintf(stderr, "Wayland error obj=%u code=%u: %s\n", args[0], args[1], msg);
		} else if (obj == wl->id_reg && op == 0) {
			uint32_t name = args[0];
			const char *iface = (const char *)&args[2];
			if (!strcmp(iface, "wl_compositor")) wl->name_comp = name;
			else if (!strcmp(iface, "wl_shm")) wl->name_shm = name;
			else if (!strcmp(iface, "xdg_wm_base")) wl->name_xdg = name;
			else if (!strcmp(iface, "wl_seat")) wl->name_seat = name;
		} else if (obj == wl->id_sync && op == 0) {
			if (sync_done) *sync_done = 1;
		} else if (obj == wl->id_xdg && op == 0) {
			uint32_t serial = args[0];
			wl_send_msg(wl->fd, wl->id_xdg, 3, &serial, 1, -1);
		} else if (obj == wl->id_xsurf && op == 0) {
			uint32_t serial = args[0];
			wl_send_msg(wl->fd, wl->id_xsurf, 4, &serial, 1, -1);
			wl->configured = 1;
		} else if (obj == wl->id_xtop && op == 1) {
			pthread_mutex_lock(&g_st.mtx);
			g_st.quit = 1;
			pthread_mutex_unlock(&g_st.mtx);
		} else if (obj == wl->id_buf[0] && op == 0) {
			wl->buf_busy[0] = 0;
		} else if (obj == wl->id_buf[1] && op == 0) {
			wl->buf_busy[1] = 0;
		} else if (obj == wl->id_seat && wl->id_seat && op == 0) {
			uint32_t caps = args[0];
			if ((caps & 1) && !wl->id_ptr) {
				wl->id_ptr = wl_alloc_id(wl);
				wl_send_msg(wl->fd, wl->id_seat, 0, &wl->id_ptr, 1, -1);
			}
			if ((caps & 4) && !wl->id_touch) {
				wl->id_touch = wl_alloc_id(wl);
				wl_send_msg(wl->fd, wl->id_seat, 2, &wl->id_touch, 1, -1);
			}
		} else if (obj == wl->id_ptr && wl->id_ptr && (op == 0 || op == 2)) {
			int idx = (op == 0) ? 2 : 1;
			wl->ptr_x = ((int32_t)args[idx]) >> 8;
			wl->ptr_y = ((int32_t)args[idx + 1]) >> 8;
		} else if (obj == wl->id_ptr && wl->id_ptr && op == 3) {
			if (args[3] == 1) handle_tap(wl->ptr_x, wl->ptr_y);
		} else if (obj == wl->id_touch && wl->id_touch && op == 0) {
			int tx = ((int32_t)args[4]) >> 8;
			int ty = ((int32_t)args[5]) >> 8;
			handle_tap(tx, ty);
		}
		off += sz;
	}
	if (off > 0) {
		memmove(rbuf, rbuf + off, rlen - off);
		rlen -= off;
	}
}

static void wl_commit_frame(wl_ctx_t *wl, int bidx)
{
	uint32_t aa[3] = { wl->id_buf[bidx], 0, 0 };
	wl_send_msg(wl->fd, wl->id_surf, 1, aa, 3, -1); /* attach */
	uint32_t da[4] = { 0, 0, WIN_W, WIN_H };
	wl_send_msg(wl->fd, wl->id_surf, 2, da, 4, -1); /* damage */
	wl_send_msg(wl->fd, wl->id_surf, 6, NULL, 0, -1); /* commit */
	wl->buf_busy[bidx] = 1;
}

static double mono_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void on_sig(int sig)
{
	(void)sig;
	g_st.quit = 1;
}

int main(void)
{
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	memset(&g_st, 0, sizeof(g_st));
	pthread_mutex_init(&g_st.mtx, NULL);
	g_st.dirty = 1;

	wl_ctx_t wl;
	memset(&wl, 0, sizeof(wl));
	wl.fd = wl_connect();
	if (wl.fd < 0) {
		fprintf(stderr, "Failed to connect to Wayland display (%s/%s)\n",
			getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "/run/weston",
			getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "wayland-1");
		return 1;
	}

	wl.next_id = 2;

	/* 1. Registry discovery + sync roundtrip (strict sequential IDs!) */
	wl.id_reg  = wl_alloc_id(&wl);
	wl.id_sync = wl_alloc_id(&wl);
	wl_send_msg(wl.fd, ID_DISPLAY, 1, &wl.id_reg, 1, -1);
	wl_send_msg(wl.fd, ID_DISPLAY, 0, &wl.id_sync, 1, -1);
	int sync_done = 0;
	for (int i = 0; i < 100 && !sync_done; i++) {
		struct pollfd p = { .fd = wl.fd, .events = POLLIN };
		if (poll(&p, 1, 50) > 0) wl_dispatch_events(&wl, &sync_done);
	}
	if (!wl.name_comp || !wl.name_shm || !wl.name_xdg) {
		fprintf(stderr, "Missing Wayland globals (comp=%u shm=%u xdg=%u)\n",
			wl.name_comp, wl.name_shm, wl.name_xdg);
		return 1;
	}

	/* 2. Bind globals & create fullscreen xdg_toplevel surface */
	wl.id_comp = wl_alloc_id(&wl);
	wl.id_shm  = wl_alloc_id(&wl);
	wl.id_xdg  = wl_alloc_id(&wl);
	wl_bind_global(&wl, wl.name_comp, "wl_compositor", 4, wl.id_comp);
	wl_bind_global(&wl, wl.name_shm,  "wl_shm",        1, wl.id_shm);
	wl_bind_global(&wl, wl.name_xdg,  "xdg_wm_base",   2, wl.id_xdg);
	if (wl.name_seat) {
		wl.id_seat = wl_alloc_id(&wl);
		wl_bind_global(&wl, wl.name_seat, "wl_seat", 5, wl.id_seat);
	}

	wl.id_surf  = wl_alloc_id(&wl);
	wl.id_xsurf = wl_alloc_id(&wl);
	wl.id_xtop  = wl_alloc_id(&wl);
	wl_send_msg(wl.fd, wl.id_comp, 0, &wl.id_surf, 1, -1);
	uint32_t xsa[2] = { wl.id_xsurf, wl.id_surf };
	wl_send_msg(wl.fd, wl.id_xdg, 2, xsa, 2, -1);
	wl_send_msg(wl.fd, wl.id_xsurf, 1, &wl.id_xtop, 1, -1);

	uint32_t ta[16];
	int tn = wl_push_str(ta, "U8500 Cellular SDR");
	wl_send_msg(wl.fd, wl.id_xtop, 2, ta, tn, -1);
	uint32_t fs_out = 0;
	wl_send_msg(wl.fd, wl.id_xtop, 11, &fs_out, 1, -1); /* set_fullscreen */
	wl_send_msg(wl.fd, wl.id_surf, 6, NULL, 0, -1);     /* initial empty commit */

	for (int i = 0; i < 100 && !wl.configured; i++) {
		struct pollfd p = { .fd = wl.fd, .events = POLLIN };
		if (poll(&p, 1, 50) > 0) wl_dispatch_events(&wl, NULL);
	}

	if (wl_create_shm(&wl) != 0) {
		perror("wl_create_shm");
		return 1;
	}

	/* Start live modem scanner thread */
	pthread_t th;
	pthread_create(&th, NULL, scanner_thread, NULL);

	/* Main 20 Hz UI loop */
	double last_draw = 0.0;
	while (!g_st.quit) {
		struct pollfd p = { .fd = wl.fd, .events = POLLIN };
		if (poll(&p, 1, 40) > 0)
			wl_dispatch_events(&wl, NULL);

		double now = mono_now();
		int need = 0;
		pthread_mutex_lock(&g_st.mtx);
		need = g_st.dirty || (g_st.scanning && (now - last_draw) >= 0.25);
		pthread_mutex_unlock(&g_st.mtx);

		if (need && (now - last_draw) >= 0.12) {
			int bidx = !wl.buf_busy[0] ? 0 : (!wl.buf_busy[1] ? 1 : -1);
			if (bidx >= 0) {
				render_frame(wl.pixels[bidx], now);
				wl_commit_frame(&wl, bidx);
				last_draw = now;
			}
		}
	}

	pthread_mutex_lock(&g_st.mtx);
	if (g_st.child_pid > 0) kill(g_st.child_pid, SIGTERM);
	pthread_mutex_unlock(&g_st.mtx);
	pthread_join(th, NULL);
	close(wl.fd);
	return 0;
}
