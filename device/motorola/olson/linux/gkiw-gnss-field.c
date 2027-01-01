// SPDX-License-Identifier: GPL-2.0-only
/*
 * gkiw-gnss-field - zero-dependency standalone QMI_LOC GNSS field-test display
 * for Motorola Razr 2019 (olson / SDM710).
 *
 * - Opens QMI_LOC (0x0010) over raw AF_QIPCRTR (no libqmi/glib needed)
 * - Displays fix state, lat/lon/alt/acc, SV C/N0 bars, AGPS status, WiFi
 *   IP:5555, and recent NMEA on /dev/dri/card1 (inner BOE 1080x2142) with
 *   fallback to /dev/dri/card0 or /dev/fb0
 * - Stamps /gkiw-field-heartbeat every second so init's watchdog stays armed
 *   only while this app is running (when /etc/gkiw/field-heartbeat is present)
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/qrtr.h>
#include <net/if.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "gkiw-font8x16.h"

#ifndef DRM_FORMAT_XRGB8888
#define DRM_FORMAT_XRGB8888	0x34325258
#endif

#define QMI_DMS_SVC		0x0002
#define DMS_GET_OP_MODE		0x002d
#define DMS_SET_OP_MODE		0x002e

#define QMI_LOC_SVC		0x0010
#define MSG_REG_EVENTS		0x0021
#define MSG_START		0x0022
#define MSG_STOP		0x0023
#define IND_POS_REPORT		0x0024
#define IND_SV_INFO		0x0025
#define IND_NMEA		0x0026
#define IND_ENGINE_STATE	0x002c

#define COL_BG		0x00081018
#define COL_BAR		0x00283240
#define COL_TEXT	0x00e4f0ff
#define COL_DIM		0x0080a0b0
#define COL_GREEN	0x0040ff70
#define COL_YELLOW	0x00ffd040
#define COL_RED		0x00ff5050
#define COL_CYAN	0x0040e0ff

#define MAX_LINES	18
#define MAX_LINE_LEN	96
#define MAX_SV		24

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

struct fb_ctx {
	int is_drm;
	int fd;
	uint32_t *pix;
	uint32_t w, h, stride_px;
	size_t map_sz;
	uint32_t handle, fb_id, crtc_id, conn_id;
};

struct sv_rec {
	uint16_t prn;
	uint8_t sys;
	uint8_t status;
	float snr;
};

struct gnss_state {
	int engine_state;
	uint32_t pos_status;
	int have_pos;
	double lat, lon;
	float alt, hor;
	int sv_total, sv_heard;
	struct sv_rec sv[MAX_SV];
	int ind_count;
	char wifi_ip[32];
	char mpss_state[32];
	char agps_status[48];
	char lines[MAX_LINES][MAX_LINE_LEN];
	int line_idx;
	time_t start_t;
};

static void put_u16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put_u32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put_u64(uint8_t *p, uint64_t v) { put_u32(p, v); put_u32(p + 4, v >> 32); }
static uint16_t get_u16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t get_u32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static double get_f64(const uint8_t *p) { double d; memcpy(&d, p, 8); return d; }
static float get_f32(const uint8_t *p) { float f; memcpy(&f, p, 4); return f; }

static void stamp_heartbeat(void)
{
	int fd = open("/gkiw-field-heartbeat", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		char buf[32];
		int n = snprintf(buf, sizeof(buf), "%ld\n", (long)time(NULL));
		(void)write(fd, buf, n);
		close(fd);
	}
}

static void read_line(const char *path, char *out, size_t sz, const char *fallback)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		snprintf(out, sz, "%s", fallback);
		return;
	}
	if (!fgets(out, (int)sz, f))
		snprintf(out, sz, "%s", fallback);
	fclose(f);
	char *nl = strchr(out, '\n');
	if (nl)
		*nl = '\0';
}

static void read_wifi_ip(char *out, size_t sz)
{
	struct ifreq ifr = { 0 };
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		snprintf(out, sz, "none");
		return;
	}
	strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
	if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
		struct sockaddr_in *sa = (struct sockaddr_in *)&ifr.ifr_addr;
		snprintf(out, sz, "%s:5555", inet_ntoa(sa->sin_addr));
	} else {
		snprintf(out, sz, "no ip");
	}
	close(fd);
}

static int fb_open_drm_path(struct fb_ctx *fb, const char *path)
{
	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -1;

	struct drm_mode_card_res res = { 0 };
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		close(fd);
		return -1;
	}
	uint32_t conns[8] = { 0 }, crtcs[8] = { 0 }, encs[8] = { 0 }, fbs[8] = { 0 };
	res.connector_id_ptr = (uintptr_t)conns;
	res.crtc_id_ptr = (uintptr_t)crtcs;
	res.encoder_id_ptr = (uintptr_t)encs;
	res.fb_id_ptr = (uintptr_t)fbs;
	if (res.count_connectors > 8) res.count_connectors = 8;
	if (res.count_crtcs > 8) res.count_crtcs = 8;
	if (res.count_encoders > 8) res.count_encoders = 8;
	if (res.count_fbs > 8) res.count_fbs = 8;
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		close(fd);
		return -1;
	}

	/* Prefer the largest connected display (inner BOE 1080x2142 on olson). */
	struct drm_mode_modeinfo best_mode = { 0 };
	uint32_t best_conn = 0, best_crtc = crtcs[0];
	uint64_t best_area = 0;
	for (uint32_t i = 0; i < res.count_connectors; i++) {
		struct drm_mode_get_connector c = { 0 };
		c.connector_id = conns[i];
		if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0 || !c.count_modes)
			continue;
		struct drm_mode_modeinfo modes[8];
		uint32_t c_encs[8];
		c.modes_ptr = (uintptr_t)modes;
		c.encoders_ptr = (uintptr_t)c_encs;
		if (c.count_modes > 8) c.count_modes = 8;
		if (c.count_encoders > 8) c.count_encoders = 8;
		c.count_props = 0;
		if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0)
			continue;
		if (c.connection == 1 && c.count_modes > 0) {
			uint64_t area = (uint64_t)modes[0].hdisplay * (uint64_t)modes[0].vdisplay;
			if (area > best_area) {
				best_area = area;
				best_conn = c.connector_id;
				best_mode = modes[0];
				if (c.encoder_id) {
					struct drm_mode_get_encoder e = { .encoder_id = c.encoder_id };
					if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &e) == 0 && e.crtc_id)
						best_crtc = e.crtc_id;
				}
			}
		}
	}
	if (!best_conn || !best_mode.hdisplay || !best_mode.vdisplay) {
		close(fd);
		return -1;
	}

	struct drm_mode_create_dumb creq = {
		.width = best_mode.hdisplay, .height = best_mode.vdisplay, .bpp = 32,
	};
	if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
		close(fd);
		return -1;
	}

	uint32_t handles[4] = { creq.handle, 0, 0, 0 };
	uint32_t pitches[4] = { creq.pitch, 0, 0, 0 };
	uint32_t offsets[4] = { 0, 0, 0, 0 };
	struct drm_mode_fb_cmd2 fcmd = {
		.width = best_mode.hdisplay, .height = best_mode.vdisplay,
		.pixel_format = DRM_FORMAT_XRGB8888,
	};
	memcpy(fcmd.handles, handles, sizeof(handles));
	memcpy(fcmd.pitches, pitches, sizeof(pitches));
	memcpy(fcmd.offsets, offsets, sizeof(offsets));
	if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fcmd) < 0) {
		close(fd);
		return -1;
	}

	struct drm_mode_map_dumb mreq = { .handle = creq.handle };
	if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
		close(fd);
		return -1;
	}
	uint32_t *pix = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
	if (pix == MAP_FAILED) {
		close(fd);
		return -1;
	}

	struct drm_mode_crtc crtc = {
		.crtc_id = best_crtc, .fb_id = fcmd.fb_id,
		.set_connectors_ptr = (uintptr_t)&best_conn, .count_connectors = 1,
		.mode = best_mode, .mode_valid = 1,
	};
	if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0)
		fprintf(stderr, "DRM_IOCTL_MODE_SETCRTC failed: %s\n", strerror(errno));
	else
		fprintf(stderr, "DRM %s: conn=%u crtc=%u fb=%u %ux%u pitch=%u\n",
			path, best_conn, best_crtc, fcmd.fb_id,
			best_mode.hdisplay, best_mode.vdisplay, creq.pitch);
	fflush(stderr);

	fb->is_drm = 1;
	fb->fd = fd;
	fb->pix = pix;
	fb->w = best_mode.hdisplay;
	fb->h = best_mode.vdisplay;
	fb->stride_px = creq.pitch / 4;
	fb->map_sz = creq.size;
	fb->handle = creq.handle;
	fb->fb_id = fcmd.fb_id;
	fb->crtc_id = best_crtc;
	fb->conn_id = best_conn;
	return 0;
}

static int fb_open_legacy(struct fb_ctx *fb)
{
	int fd = open("/dev/fb0", O_RDWR);
	if (fd < 0)
		return -1;
	struct fb_var_screeninfo vi;
	struct fb_fix_screeninfo fi;
	if (ioctl(fd, FBIOGET_VSCREENINFO, &vi) < 0 ||
	    ioctl(fd, FBIOGET_FSCREENINFO, &fi) < 0) {
		close(fd);
		return -1;
	}
	uint32_t *pix = mmap(NULL, fi.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (pix == MAP_FAILED) {
		close(fd);
		return -1;
	}
	fb->is_drm = 0;
	fb->fd = fd;
	fb->pix = pix;
	fb->w = vi.xres;
	fb->h = vi.yres;
	fb->stride_px = fi.line_length / 4;
	fb->map_sz = fi.smem_len;
	return 0;
}

static void fill_rect(struct fb_ctx *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t col)
{
	if (x >= fb->w || y >= fb->h) return;
	if (x + w > fb->w) w = fb->w - x;
	if (y + h > fb->h) h = fb->h - y;
	for (uint32_t yy = y; yy < y + h; yy++) {
		uint32_t *row = fb->pix + yy * fb->stride_px;
		for (uint32_t xx = x; xx < x + w; xx++) row[xx] = col;
	}
}

static void draw_char(struct fb_ctx *fb, uint32_t x, uint32_t y, unsigned char c, uint32_t fg, uint32_t bg, int scale)
{
	if (c < 32 || c > 127) c = '?';
	const uint8_t *g = gkiw_font8x16[c - 32];
	for (int r = 0; r < 16; r++) {
		uint8_t bits = g[r];
		for (int col = 0; col < 8; col++) {
			uint32_t px = (bits & (0x80 >> col)) ? fg : bg;
			fill_rect(fb, x + col * scale, y + r * scale, scale, scale, px);
		}
	}
}

static void draw_str(struct fb_ctx *fb, uint32_t x, uint32_t y, const char *s, uint32_t fg, uint32_t bg, int scale)
{
	for (; *s; s++, x += 8 * scale) {
		if (x + 8 * scale > fb->w) break;
		draw_char(fb, x, y, (unsigned char)*s, fg, bg, scale);
	}
}

static void render(struct fb_ctx *fb, const struct gnss_state *st)
{
	if (!fb->pix) return;
	fill_rect(fb, 0, 0, fb->w, fb->h, COL_BG);

	int sc = (fb->w >= 1000) ? 2 : 1;
	int lh = 18 * sc;
	uint32_t y = 24;
	char buf[128];

	draw_str(fb, 24, y, "OLSON GNSS FIELD TEST", COL_CYAN, COL_BG, sc);
	y += lh + 8;
	fill_rect(fb, 24, y, fb->w - 48, 2, COL_BAR);
	y += 14;

	long up = (long)(time(NULL) - st->start_t);
	snprintf(buf, sizeof(buf), "MPSS: %-10s  UP: %lds  IND: %d",
		 st->mpss_state, up, st->ind_count);
	draw_str(fb, 24, y, buf, COL_TEXT, COL_BG, sc);
	y += lh;

	snprintf(buf, sizeof(buf), "AGPS: %s", st->agps_status);
	draw_str(fb, 24, y, buf,
		 strstr(st->agps_status, "XTRA_OK") ? COL_GREEN : COL_YELLOW, COL_BG, sc);
	y += lh;

	snprintf(buf, sizeof(buf), "ADB TCP: %s", st->wifi_ip);
	draw_str(fb, 24, y, buf,
		 (st->wifi_ip[0] >= '0' && st->wifi_ip[0] <= '9') ? COL_GREEN : COL_YELLOW, COL_BG, sc);
	y += lh + 8;

	const char *fst = st->pos_status == 0 ? "FIX!" :
			  st->pos_status == 1 ? "SEARCHING" :
			  st->pos_status == 2 ? "NO FIX" : "IDLE";
	uint32_t fcol = st->pos_status == 0 ? COL_GREEN :
			st->pos_status == 1 ? COL_YELLOW : COL_RED;
	snprintf(buf, sizeof(buf), "STATUS: %s  (SV %d/%d)", fst, st->sv_heard, st->sv_total);
	draw_str(fb, 24, y, buf, fcol, COL_BG, sc);
	y += lh;

	if (st->have_pos) {
		snprintf(buf, sizeof(buf), "LAT: %.6f  LON: %.6f", st->lat, st->lon);
		draw_str(fb, 24, y, buf, COL_GREEN, COL_BG, sc);
		y += lh;
		snprintf(buf, sizeof(buf), "ALT: %.1fm   ACC: %.1fm", st->alt, st->hor);
		draw_str(fb, 24, y, buf, COL_GREEN, COL_BG, sc);
		y += lh;
	} else {
		draw_str(fb, 24, y, "LAT: ---        LON: ---", COL_DIM, COL_BG, sc);
		y += lh;
	}

	y += 14;
	draw_str(fb, 24, y, "SATELLITES (C/N0 dB-Hz):", COL_CYAN, COL_BG, sc);
	y += lh;
	uint32_t bar_h = 160, bar_w = 28;
	fill_rect(fb, 24, y, fb->w - 48, bar_h, COL_BAR);
	int shown = 0;
	for (int i = 0; i < st->sv_total && i < MAX_SV; i++) {
		if (st->sv[i].snr <= 0) continue;
		uint32_t bx = 32 + shown * (bar_w + 12);
		if (bx + bar_w > fb->w - 32) break;
		uint32_t bh = (uint32_t)((st->sv[i].snr / 50.0f) * (bar_h - 12));
		if (bh > bar_h - 12) bh = bar_h - 12;
		uint32_t bc = st->sv[i].snr >= 30 ? COL_GREEN :
			      st->sv[i].snr >= 20 ? COL_YELLOW : COL_RED;
		fill_rect(fb, bx, y + bar_h - bh - 6, bar_w, bh, bc);
		shown++;
	}
	y += bar_h + 18;

	draw_str(fb, 24, y, "RECENT NMEA:", COL_CYAN, COL_BG, sc);
	y += lh;
	for (int i = 0; i < MAX_LINES; i++) {
		int idx = (st->line_idx + i) % MAX_LINES;
		if (!st->lines[idx][0]) continue;
		if (y + 18 > fb->h - 12) break;
		draw_str(fb, 24, y, st->lines[idx], COL_TEXT, COL_BG, 1);
		y += 18;
	}
	if (fb->is_drm) {
		struct drm_mode_fb_dirty_cmd dcmd = { .fb_id = fb->fb_id };
		if (ioctl(fb->fd, DRM_IOCTL_MODE_DIRTYFB, &dcmd) < 0 && errno != ENOSYS) {
			struct drm_mode_crtc crtc = {
				.crtc_id = fb->crtc_id,
				.fb_id = fb->fb_id,
				.set_connectors_ptr = (uintptr_t)&fb->conn_id,
				.count_connectors = 1,
			};
			(void)ioctl(fb->fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
		}
	}
}

static int tlv_add(uint8_t *buf, int off, uint8_t type, const void *data, uint16_t len)
{
	buf[off] = type;
	put_u16(buf + off + 1, len);
	memcpy(buf + off + 3, data, len);
	return off + 3 + len;
}

static int qmi_send(int fd, const struct sockaddr_qrtr *dst, uint16_t txn,
		    uint16_t msg_id, const uint8_t *tlvs, uint16_t tlv_len)
{
	uint8_t pkt[256];
	pkt[0] = 0x00;
	put_u16(pkt + 1, txn);
	put_u16(pkt + 3, msg_id);
	put_u16(pkt + 5, tlv_len);
	if (tlv_len) memcpy(pkt + 7, tlvs, tlv_len);
	return sendto(fd, pkt, 7 + tlv_len, 0, (const struct sockaddr *)dst, sizeof(*dst));
}

static int find_qrtr_svc(int fd, uint32_t service, struct sockaddr_qrtr *out)
{
	struct sockaddr_qrtr sq = { .sq_family = AF_QIPCRTR, .sq_node = 0, .sq_port = 0 };
	socklen_t sl = sizeof(sq);
	if (getsockname(fd, (struct sockaddr *)&sq, &sl) < 0) return -1;
	sq.sq_port = QRTR_PORT_CTRL;
	struct qrtr_ctrl_pkt pkt = { .cmd = QRTR_TYPE_NEW_LOOKUP };
	pkt.server.service = service;
	if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&sq, sizeof(sq)) < 0) return -1;
	struct timeval tv = { .tv_sec = 2 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	for (;;) {
		struct qrtr_ctrl_pkt rp;
		if (recv(fd, &rp, sizeof(rp), 0) <= 0) return -1;
		if (rp.cmd == QRTR_TYPE_NEW_SERVER && rp.server.service == service) {
			out->sq_family = AF_QIPCRTR;
			out->sq_node = rp.server.node;
			out->sq_port = rp.server.port;
			return 0;
		}
	}
}

static void ensure_dms_online(void)
{
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	struct sockaddr_qrtr dms = { 0 };
	if (fd < 0) return;
	if (find_qrtr_svc(fd, QMI_DMS_SVC, &dms) < 0) {
		close(fd);
		return;
	}
	uint8_t buf[256], tlvs[8];
	uint8_t mode = 0xff;
	qmi_send(fd, &dms, 1, DMS_GET_OP_MODE, NULL, 0);
	for (int tries = 0; tries < 4; tries++) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		if (n < 7) break;
		if (buf[0] != 0x02 || get_u16(buf + 3) != DMS_GET_OP_MODE) continue;
		uint16_t tlen = get_u16(buf + 5);
		if (7 + tlen > n) break;
		for (uint16_t off = 7; off + 3 <= 7 + tlen; ) {
			uint8_t t = buf[off];
			uint16_t l = get_u16(buf + off + 1);
			off += 3;
			if (off + l > 7 + tlen) break;
			if (t == 0x01 && l >= 1) mode = buf[off];
			off += l;
		}
		break;
	}
	if (mode != 0x00) {
		tlvs[0] = 0x00;
		int tlen = tlv_add(buf, 0, 0x01, tlvs, 1);
		qmi_send(fd, &dms, 2, DMS_SET_OP_MODE, buf, (uint16_t)tlen);
		(void)recv(fd, buf, sizeof(buf), 0);
	}
	close(fd);
}

static void push_line(struct gnss_state *st, const char *s)
{
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
	if (n >= MAX_LINE_LEN) n = MAX_LINE_LEN - 1;
	memcpy(st->lines[st->line_idx], s, n);
	st->lines[st->line_idx][n] = '\0';
	st->line_idx = (st->line_idx + 1) % MAX_LINES;
}

static void handle_ind(struct gnss_state *st, uint16_t msg_id, const uint8_t *p, uint16_t len, FILE *logf)
{
	uint16_t off = 0;
	if (msg_id == IND_NMEA) {
		while (off + 3 <= len) {
			uint8_t t = p[off];
			uint16_t l = get_u16(p + off + 1);
			off += 3;
			if (off + l > len) break;
			if (t == 0x01) {
				char tmp[128];
				size_t cp = l < sizeof(tmp) - 1 ? l : sizeof(tmp) - 1;
				memcpy(tmp, p + off, cp);
				tmp[cp] = '\0';
				push_line(st, tmp);
				if (logf) {
					fputs(tmp, logf);
					if (cp && tmp[cp - 1] != '\n') fputc('\n', logf);
					fflush(logf);
				}
			}
			off += l;
		}
	} else if (msg_id == IND_ENGINE_STATE) {
		while (off + 3 <= len) {
			uint8_t t = p[off];
			uint16_t l = get_u16(p + off + 1);
			off += 3;
			if (off + l > len) break;
			if (t == 0x01 && l == 4) st->engine_state = (int)get_u32(p + off);
			off += l;
		}
	} else if (msg_id == IND_SV_INFO) {
		while (off + 3 <= len) {
			uint8_t t = p[off];
			uint16_t l = get_u16(p + off + 1);
			off += 3;
			if (off + l > len) break;
			if (t == 0x10 && l >= 1) {
				uint8_t cnt = p[off];
				int pos = off + 1, heard = 0, out = 0;
				for (int i = 0; i < cnt && pos + 21 <= off + l; i++, pos += 21) {
					float snr = get_f32(p + pos + 17);
					if (snr > 0) heard++;
					if (out < MAX_SV) {
						st->sv[out].sys = (uint8_t)get_u32(p + pos + 4);
						st->sv[out].prn = get_u16(p + pos + 8);
						st->sv[out].status = (uint8_t)get_u32(p + pos + 12);
						st->sv[out].snr = snr;
						out++;
					}
				}
				st->sv_total = out;
				st->sv_heard = heard;
			}
			off += l;
		}
	} else if (msg_id == IND_POS_REPORT) {
		uint32_t status = 99;
		int has_ll = 0;
		double lat = 0, lon = 0;
		float alt = 0, hor = 0;
		while (off + 3 <= len) {
			uint8_t t = p[off];
			uint16_t l = get_u16(p + off + 1);
			off += 3;
			if (off + l > len) break;
			if (t == 0x01 && l == 4) status = get_u32(p + off);
			else if (t == 0x10 && l == 8) { lat = get_f64(p + off); has_ll |= 1; }
			else if (t == 0x11 && l == 8) { lon = get_f64(p + off); has_ll |= 2; }
			else if (t == 0x12 && l == 4) hor = get_f32(p + off);
			else if (t == 0x16 && l == 4) alt = get_f32(p + off);
			off += l;
		}
		st->pos_status = status;
		if (has_ll == 3 && status == 0) {
			st->have_pos = 1;
			st->lat = lat;
			st->lon = lon;
			st->alt = alt;
			st->hor = hor;
			if (logf) {
				fprintf(logf, "[FIX] lat=%.6f lon=%.6f alt=%.1f acc=%.1fm\n", lat, lon, alt, hor);
				fflush(logf);
			}
		}
	}
}

static void refresh_meta(struct gnss_state *st)
{
	read_wifi_ip(st->wifi_ip, sizeof(st->wifi_ip));
	read_line("/sys/class/remoteproc/remoteproc0/state", st->mpss_state, sizeof(st->mpss_state), "n/a");
	read_line("/run/gkiw-agps-status", st->agps_status, sizeof(st->agps_status), "n/a");
}

int main(void)
{
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	struct fb_ctx fb = { .fd = -1 };
	if (fb_open_drm_path(&fb, "/dev/dri/card1") < 0 &&
	    fb_open_drm_path(&fb, "/dev/dri/card0") < 0 &&
	    fb_open_legacy(&fb) < 0)
		fprintf(stderr, "warning: no display (/dev/dri/card1, card0, or /dev/fb0)\n");

	struct gnss_state st = { .pos_status = 99, .start_t = time(NULL) };
	refresh_meta(&st);
	stamp_heartbeat();
	render(&fb, &st);

	FILE *logf = fopen("/tmp/gnss-nmea.log", "a");
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	struct sockaddr_qrtr loc = { 0 };
	while (!g_stop && fd >= 0 && find_qrtr_svc(fd, QMI_LOC_SVC, &loc) < 0) {
		stamp_heartbeat();
		refresh_meta(&st);
		render(&fb, &st);
		sleep(1);
	}

	if (!g_stop && fd >= 0) {
		ensure_dms_online();

		uint8_t tlvs[64], tmp[8];
		put_u64(tmp, 0x87ULL);
		int tlen = tlv_add(tlvs, 0, 0x01, tmp, 8);
		qmi_send(fd, &loc, 1, MSG_REG_EVENTS, tlvs, tlen);

		tlen = 0;
		tmp[0] = 1;
		tlen = tlv_add(tlvs, tlen, 0x01, tmp, 1);
		put_u32(tmp, 1);
		tlen = tlv_add(tlvs, tlen, 0x10, tmp, 4);
		put_u32(tmp, 1);
		tlen = tlv_add(tlvs, tlen, 0x12, tmp, 4);
		put_u32(tmp, 1000);
		tlen = tlv_add(tlvs, tlen, 0x13, tmp, 4);
		qmi_send(fd, &loc, 2, MSG_START, tlvs, tlen);
	}

	struct timeval tv = { .tv_sec = 1 };
	if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	uint8_t buf[2048];
	time_t last_ui = 0;

	while (!g_stop) {
		if (fd >= 0) {
			ssize_t n = recv(fd, buf, sizeof(buf), 0);
			if (n >= 7) {
				uint8_t flags = buf[0];
				uint16_t msg_id = get_u16(buf + 3);
				uint16_t len = get_u16(buf + 5);
				if (flags == 0x04 && 7 + len <= n) {
					st.ind_count++;
					handle_ind(&st, msg_id, buf + 7, len, logf);
				}
			}
		}
		time_t now = time(NULL);
		if (now != last_ui) {
			last_ui = now;
			stamp_heartbeat();
			refresh_meta(&st);
			render(&fb, &st);
		}
	}

	if (fd >= 0) {
		uint8_t tlvs[16], tmp[1] = { 1 };
		int tlen = tlv_add(tlvs, 0, 0x01, tmp, 1);
		qmi_send(fd, &loc, 3, MSG_STOP, tlvs, tlen);
		close(fd);
	}
	if (logf) fclose(logf);
	if (fb.pix) munmap(fb.pix, fb.map_sz);
	if (fb.fd >= 0) close(fb.fd);
	return 0;
}
