// SPDX-License-Identifier: GPL-2.0-only
/*
 * gkiw-rhodium-gnss-screen - standalone RGB565 DRM GNSS status display for
 * HTC Touch Pro2 (Rhodium / MSM7200A).
 *
 * Auto-discovers the SMD GPSNMEA tty via
 * /sys/class/tty/ttyRPMSG<N>/device/smd_channel == "GPSNMEA", enables the
 * MSM7200A PDAPI GNSS engine, parses live NMEA (GGA/RMC/GSA/GSV), logs raw
 * NMEA to /tmp/gnss-nmea.log, stamps /gkiw-field-heartbeat, and renders a
 * live dashboard (Wi-Fi IP, ADB TCP status, battery, NTP/XTRA status, fix
 * info, satellite C/N0 bars, and recent NMEA lines) on the 480x800 MDP2 panel.
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#include "../../../../global/harness/linux/gkiw-font8x16.h"

#ifndef DRM_FORMAT_RGB565
#define DRM_FORMAT_RGB565	0x36314752
#endif

#define GNSS_SYS_ENABLE		"/sys/bus/platform/devices/soc:gnss/enable"
#define GNSS_SYS_STATUS		"/sys/bus/platform/devices/soc:gnss/status"
#define AGPS_STATUS_PATH	"/run/gkiw-agps-status"
#define NMEA_LOG_PATH		"/tmp/gnss-nmea.log"
#define HEARTBEAT_PATH		"/gkiw-field-heartbeat"

#define MAX_SATS		24
#define MAX_LINES		11
#define MAX_LINE_LEN		58

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
	return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

#define COL_BG		rgb565(8, 16, 24)
#define COL_PANEL	rgb565(18, 28, 42)
#define COL_BAR_BG	rgb565(36, 48, 64)
#define COL_TEXT	rgb565(228, 240, 255)
#define COL_DIM		rgb565(128, 160, 176)
#define COL_GREEN	rgb565(64, 255, 112)
#define COL_YELLOW	rgb565(255, 208, 64)
#define COL_RED		rgb565(255, 80, 80)
#define COL_CYAN	rgb565(64, 224, 255)

static volatile sig_atomic_t stop_flag;

struct sat_info {
	int prn;
	int elev;
	int azim;
	int cn0;
};

struct gnss_state {
	char tty_path[64];
	char wifi_ip[48];
	char agps_status[64];
	int batt_mv;
	int batt_ma;
	int batt_pct;

	int fix_quality;
	int fix_type;
	int sats_used;
	int sats_in_view;
	double hdop;
	double lat, lon, alt, speed_kmh;
	char ns, ew, rmc_status;
	int have_pos;
	char utc[16];
	char date[16];

	struct sat_info sats[MAX_SATS];
	int sat_count;
	struct sat_info gsv_tmp[MAX_SATS];
	int gsv_tmp_count;

	char lines[MAX_LINES][MAX_LINE_LEN];
	int line_count;
	int line_next;
	unsigned int nmea_total;
	time_t last_nmea_sec;
};

struct display {
	int fd;
	int active;
	uint32_t crtc_id;
	uint32_t connector_id;
	struct drm_mode_modeinfo mode;
	uint32_t handle;
	uint32_t fb_id;
	uint32_t pitch;
	uint32_t width, height;
	size_t size;
	uint16_t *pixels;
};

static struct gnss_state st;
static struct display dpy;

static void on_sig(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static int read_first_line(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, sz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return 0;
}

static int write_str_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, s, strlen(s));
	close(fd);
	return n < 0 ? -1 : 0;
}

static int find_smd_tty(const char *target, char *out, size_t out_sz)
{
	DIR *dir = opendir("/sys/class/tty");
	struct dirent *de;

	if (!dir)
		return -1;
	while ((de = readdir(dir)) != NULL) {
		char path[256], name[64];

		if (strncmp(de->d_name, "ttyRPMSG", 8) != 0)
			continue;
		snprintf(path, sizeof(path),
			 "/sys/class/tty/%s/device/smd_channel", de->d_name);
		if (read_first_line(path, name, sizeof(name)) == 0 &&
		    strcmp(name, target) == 0) {
			snprintf(out, out_sz, "/dev/%s", de->d_name);
			closedir(dir);
			return 0;
		}
	}
	closedir(dir);
	return -1;
}

static void refresh_sys_info(void)
{
	struct ifaddrs *ifa = NULL, *p;
	char buf[64];

	strcpy(st.wifi_ip, "disconnected");
	if (getifaddrs(&ifa) == 0) {
		for (p = ifa; p; p = p->ifa_next) {
			if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET)
				continue;
			if (strcmp(p->ifa_name, "wlan0") != 0)
				continue;
			inet_ntop(AF_INET,
				  &((struct sockaddr_in *)p->ifa_addr)->sin_addr,
				  st.wifi_ip, sizeof(st.wifi_ip));
			break;
		}
		freeifaddrs(ifa);
	}

	if (read_first_line(AGPS_STATUS_PATH, st.agps_status,
			    sizeof(st.agps_status)) < 0)
		strcpy(st.agps_status, "WAIT");

	if (read_first_line("/sys/class/power_supply/battery/voltage_now",
			    buf, sizeof(buf)) == 0)
		st.batt_mv = atoi(buf) / 1000;
	if (read_first_line("/sys/class/power_supply/battery/current_now",
			    buf, sizeof(buf)) == 0)
		st.batt_ma = atoi(buf) / 1000;
	if (read_first_line("/sys/class/power_supply/battery/capacity",
			    buf, sizeof(buf)) == 0)
		st.batt_pct = atoi(buf);
}

static int drm_init(void)
{
	struct drm_mode_card_res res = {0};
	uint32_t conns[8], crtcs[8];
	struct drm_mode_get_connector conn = {0};
	struct drm_mode_modeinfo modes[8];
	struct drm_mode_create_dumb dumb = {0};
	struct drm_mode_fb_cmd2 fb = {0};
	struct drm_mode_map_dumb map = {0};
	struct drm_mode_crtc crtc = {0};

	dpy.fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (dpy.fd < 0)
		return -1;

	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.count_connectors = 8;
	res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
	res.count_crtcs = 8;
	if (ioctl(dpy.fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0 ||
	    res.count_connectors == 0 || res.count_crtcs == 0)
		goto fail;

	dpy.connector_id = conns[0];
	dpy.crtc_id = crtcs[0];

	conn.connector_id = dpy.connector_id;
	conn.modes_ptr = (uint64_t)(uintptr_t)modes;
	conn.count_modes = 8;
	if (ioctl(dpy.fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0 ||
	    conn.count_modes == 0)
		goto fail;

	dpy.mode = modes[0];
	dpy.width = dpy.mode.hdisplay;
	dpy.height = dpy.mode.vdisplay;

	dumb.width = dpy.width;
	dumb.height = dpy.height;
	dumb.bpp = 16;
	if (ioctl(dpy.fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) < 0)
		goto fail;

	dpy.handle = dumb.handle;
	dpy.pitch = dumb.pitch;
	dpy.size = dumb.size;

	fb.width = dpy.width;
	fb.height = dpy.height;
	fb.pixel_format = DRM_FORMAT_RGB565;
	fb.handles[0] = dpy.handle;
	fb.pitches[0] = dpy.pitch;
	if (ioctl(dpy.fd, DRM_IOCTL_MODE_ADDFB2, &fb) < 0)
		goto fail;
	dpy.fb_id = fb.fb_id;

	map.handle = dpy.handle;
	if (ioctl(dpy.fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0)
		goto fail;

	dpy.pixels = mmap(NULL, dpy.size, PROT_READ | PROT_WRITE, MAP_SHARED,
			  dpy.fd, map.offset);
	if (dpy.pixels == MAP_FAILED)
		goto fail;

	crtc.crtc_id = dpy.crtc_id;
	crtc.fb_id = dpy.fb_id;
	crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&dpy.connector_id;
	crtc.count_connectors = 1;
	crtc.mode = dpy.mode;
	crtc.mode_valid = 1;
	if (ioctl(dpy.fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0)
		goto fail;

	dpy.active = 1;
	return 0;

fail:
	if (dpy.fd >= 0)
		close(dpy.fd);
	dpy.fd = -1;
	return -1;
}

static void drm_flush(void)
{
	struct drm_mode_fb_dirty_cmd dirty = {0};

	if (!dpy.active)
		return;
	dirty.fb_id = dpy.fb_id;
	ioctl(dpy.fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
}

static void fill_rect(int x, int y, int w, int h, uint16_t col)
{
	int row, col_x;
	int stride = dpy.pitch / 2;

	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > (int)dpy.width) w = (int)dpy.width - x;
	if (y + h > (int)dpy.height) h = (int)dpy.height - y;
	if (w <= 0 || h <= 0)
		return;

	for (row = y; row < y + h; row++) {
		uint16_t *p = dpy.pixels + row * stride + x;
		for (col_x = 0; col_x < w; col_x++)
			p[col_x] = col;
	}
}

static void draw_char(int x, int y, char c, uint16_t fg, uint16_t bg, int scale)
{
	int r, b, sy, sx;
	int stride = dpy.pitch / 2;
	const uint8_t *glyph;

	if ((unsigned char)c < 32 || (unsigned char)c > 127)
		c = '?';
	glyph = gkiw_font8x16[(unsigned char)c - 32];

	for (r = 0; r < 16; r++) {
		uint8_t bits = glyph[r];
		for (b = 0; b < 8; b++) {
			uint16_t col = (bits & (0x80 >> b)) ? fg : bg;
			for (sy = 0; sy < scale; sy++) {
				int py = y + r * scale + sy;
				if (py < 0 || py >= (int)dpy.height)
					continue;
				for (sx = 0; sx < scale; sx++) {
					int px = x + b * scale + sx;
					if (px >= 0 && px < (int)dpy.width)
						dpy.pixels[py * stride + px] = col;
				}
			}
		}
	}
}

static void draw_text(int x, int y, const char *s, uint16_t fg, uint16_t bg,
		      int scale)
{
	while (*s) {
		if (x + 8 * scale > (int)dpy.width)
			break;
		draw_char(x, y, *s++, fg, bg, scale);
		x += 8 * scale;
	}
}

static double parse_dm(const char *s, char hemi)
{
	double v = atof(s);
	int deg = (int)(v / 100.0);
	double min = v - deg * 100.0;
	double res = deg + min / 60.0;

	if (hemi == 'S' || hemi == 'W')
		res = -res;
	return res;
}

static int split_csv(char *line, char **fields, int maxf)
{
	int n = 0;
	char *p = line;

	while (n < maxf) {
		fields[n++] = p;
		p = strchr(p, ',');
		if (!p)
			break;
		*p++ = '\0';
	}
	return n;
}

static void parse_nmea(const char *raw)
{
	char copy[128];
	char *f[24];
	char *star;
	int nf;

	if (raw[0] != '$')
		return;

	st.nmea_total++;
	st.last_nmea_sec = time(NULL);

	snprintf(st.lines[st.line_next], MAX_LINE_LEN, "%s", raw);
	st.line_next = (st.line_next + 1) % MAX_LINES;
	if (st.line_count < MAX_LINES)
		st.line_count++;

	snprintf(copy, sizeof(copy), "%s", raw);
	star = strchr(copy, '*');
	if (star)
		*star = '\0';
	nf = split_csv(copy, f, 24);
	if (nf < 2)
		return;

	if (strlen(f[0]) >= 6 && strcmp(f[0] + 3, "GGA") == 0 && nf >= 10) {
		if (f[1][0])
			snprintf(st.utc, sizeof(st.utc), "%.2s:%.2s:%.2s",
				 f[1], f[1] + 2, f[1] + 4);
		st.fix_quality = atoi(f[6]);
		st.sats_used = atoi(f[7]);
		if (f[8][0])
			st.hdop = atof(f[8]);
		if (f[9][0])
			st.alt = atof(f[9]);
		if (st.fix_quality > 0 && f[2][0] && f[4][0]) {
			st.ns = f[3][0] ? f[3][0] : 'N';
			st.ew = f[5][0] ? f[5][0] : 'E';
			st.lat = parse_dm(f[2], st.ns);
			st.lon = parse_dm(f[4], st.ew);
			st.have_pos = 1;
		}
	} else if (strlen(f[0]) >= 6 && strcmp(f[0] + 3, "RMC") == 0 && nf >= 10) {
		if (f[1][0])
			snprintf(st.utc, sizeof(st.utc), "%.2s:%.2s:%.2s",
				 f[1], f[1] + 2, f[1] + 4);
		st.rmc_status = f[2][0];
		if (f[9][0] && strlen(f[9]) >= 6)
			snprintf(st.date, sizeof(st.date), "20%.2s-%.2s-%.2s",
				 f[9] + 4, f[9] + 2, f[9]);
		if (f[7][0])
			st.speed_kmh = atof(f[7]) * 1.852;
		if (st.rmc_status == 'A' && f[3][0] && f[5][0]) {
			st.ns = f[4][0] ? f[4][0] : 'N';
			st.ew = f[6][0] ? f[6][0] : 'E';
			st.lat = parse_dm(f[3], st.ns);
			st.lon = parse_dm(f[5], st.ew);
			st.have_pos = 1;
		}
	} else if (strlen(f[0]) >= 6 && strcmp(f[0] + 3, "GSA") == 0 && nf >= 3) {
		st.fix_type = atoi(f[2]);
	} else if (strlen(f[0]) >= 6 && strcmp(f[0] + 3, "GSV") == 0 && nf >= 4) {
		int total = atoi(f[1]);
		int num = atoi(f[2]);
		int i;

		st.sats_in_view = atoi(f[3]);
		if (num == 1)
			st.gsv_tmp_count = 0;
		for (i = 4; i + 3 < nf && st.gsv_tmp_count < MAX_SATS; i += 4) {
			if (!f[i][0])
				continue;
			st.gsv_tmp[st.gsv_tmp_count].prn = atoi(f[i]);
			st.gsv_tmp[st.gsv_tmp_count].elev = atoi(f[i + 1]);
			st.gsv_tmp[st.gsv_tmp_count].azim = atoi(f[i + 2]);
			st.gsv_tmp[st.gsv_tmp_count].cn0 = atoi(f[i + 3]);
			st.gsv_tmp_count++;
		}
		if (num >= total && total > 0) {
			memcpy(st.sats, st.gsv_tmp,
			       sizeof(st.sats[0]) * st.gsv_tmp_count);
			st.sat_count = st.gsv_tmp_count;
		}
	}
}

static void render(void)
{
	char line[128];
	time_t now = time(NULL);
	struct tm tm;
	int y = 8, i;
	uint16_t fix_col;
	const char *fix_str;

	if (!dpy.active)
		return;

	gmtime_r(&now, &tm);
	fill_rect(0, 0, dpy.width, dpy.height, COL_BG);

	/* Header bar */
	fill_rect(0, 0, dpy.width, 40, COL_PANEL);
	snprintf(line, sizeof(line), "RHODIUM GNSS  %02d:%02d:%02d UTC",
		 tm.tm_hour, tm.tm_min, tm.tm_sec);
	draw_text(10, 12, line, COL_CYAN, COL_PANEL, 1);
	snprintf(line, sizeof(line), "%d%% %dmV %+dmA",
		 st.batt_pct, st.batt_mv, st.batt_ma);
	draw_text(300, 12, line,
		  st.batt_pct < 25 ? COL_RED : COL_GREEN, COL_PANEL, 1);
	y = 48;

	/* Wi-Fi + ADB TCP + AGPS */
	snprintf(line, sizeof(line), "WIFI: %-16s  ADB: :5555", st.wifi_ip);
	draw_text(10, y, line,
		  strcmp(st.wifi_ip, "disconnected") == 0 ? COL_YELLOW : COL_GREEN,
		  COL_BG, 1);
	y += 20;
	snprintf(line, sizeof(line), "TTY : %-16s  NMEA: %u",
		 st.tty_path[0] ? st.tty_path : "none", st.nmea_total);
	draw_text(10, y, line, COL_TEXT, COL_BG, 1);
	y += 20;
	snprintf(line, sizeof(line), "AGPS: %s", st.agps_status);
	draw_text(10, y, line,
		  strstr(st.agps_status, "XTRA_OK") ? COL_GREEN : COL_YELLOW,
		  COL_BG, 1);
	y += 26;

	/* Fix box */
	fill_rect(8, y, dpy.width - 16, 118, COL_PANEL);
	if (st.fix_type == 3 || (st.fix_quality > 0 && st.have_pos)) {
		fix_str = st.fix_type == 3 ? "3D FIX" : "2D FIX";
		fix_col = COL_GREEN;
	} else if (st.sat_count > 0 || st.sats_in_view > 0) {
		fix_str = "SEARCHING";
		fix_col = COL_YELLOW;
	} else {
		fix_str = "NO FIX";
		fix_col = COL_RED;
	}
	draw_text(16, y + 8, fix_str, fix_col, COL_PANEL, 2);
	snprintf(line, sizeof(line), "SATS: %d used / %d view  HDOP: %.1f",
		 st.sats_used, st.sats_in_view, st.hdop);
	draw_text(210, y + 16, line, COL_TEXT, COL_PANEL, 1);

	if (st.have_pos) {
		snprintf(line, sizeof(line), "LAT: %+11.6f   LON: %+11.6f",
			 st.lat, st.lon);
		draw_text(16, y + 52, line, COL_TEXT, COL_PANEL, 1);
		snprintf(line, sizeof(line), "ALT: %6.1f m   SPD: %5.1f km/h",
			 st.alt, st.speed_kmh);
		draw_text(16, y + 74, line, COL_TEXT, COL_PANEL, 1);
		snprintf(line, sizeof(line), "GPS TIME: %s %s",
			 st.date[0] ? st.date : "----",
			 st.utc[0] ? st.utc : "--:--:--");
		draw_text(16, y + 96, line, COL_DIM, COL_PANEL, 1);
	} else {
		draw_text(16, y + 58, "Waiting for clear-sky satellite lock...",
			  COL_DIM, COL_PANEL, 1);
		snprintf(line, sizeof(line), "GPS UTC: %s",
			 st.utc[0] ? st.utc : "--:--:--");
		draw_text(16, y + 84, line, COL_DIM, COL_PANEL, 1);
	}
	y += 128;

	/* Satellite C/N0 bars (2 columns x 8 rows = up to 16 sats) */
	draw_text(10, y, "SATELLITES (PRN / C/N0 dB-Hz)", COL_CYAN, COL_BG, 1);
	y += 20;
	for (i = 0; i < 16; i++) {
		int col = i / 8;
		int row = i % 8;
		int bx = 10 + col * 235;
		int by = y + row * 22;

		if (i < st.sat_count) {
			int cn0 = st.sats[i].cn0;
			int bw = cn0 > 50 ? 110 : (cn0 * 110) / 50;
			uint16_t bcol = cn0 >= 30 ? COL_GREEN :
					cn0 >= 18 ? COL_YELLOW : COL_RED;

			snprintf(line, sizeof(line), "%02d", st.sats[i].prn);
			draw_text(bx, by, line, COL_TEXT, COL_BG, 1);
			fill_rect(bx + 24, by + 2, 110, 12, COL_BAR_BG);
			if (bw > 0)
				fill_rect(bx + 24, by + 2, bw, 12, bcol);
			snprintf(line, sizeof(line), "%2d", cn0);
			draw_text(bx + 140, by, line, bcol, COL_BG, 1);
		}
	}
	y += 8 * 22 + 10;

	/* Live NMEA lines */
	fill_rect(8, y, dpy.width - 16, dpy.height - y - 8, COL_PANEL);
	draw_text(14, y + 6, "RAW NMEA (GPSNMEA)", COL_CYAN, COL_PANEL, 1);
	for (i = 0; i < st.line_count && i < MAX_LINES; i++) {
		int idx = (st.line_next - st.line_count + i + MAX_LINES) % MAX_LINES;
		draw_text(14, y + 26 + i * 18, st.lines[idx], COL_DIM, COL_PANEL, 1);
	}

	drm_flush();
}

static void stamp_heartbeat(void)
{
	int fd = open(HEARTBEAT_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		(void)!write(fd, "1\n", 2);
		close(fd);
	}
}

int main(void)
{
	int tty_fd = -1;
	FILE *nmea_log;
	char rbuf[512], linebuf[256];
	size_t llen = 0;
	time_t last_draw = 0;

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	drm_init();

	if (find_smd_tty("GPSNMEA", st.tty_path, sizeof(st.tty_path)) == 0) {
		struct termios tio;

		tty_fd = open(st.tty_path, O_RDWR | O_NOCTTY | O_NONBLOCK);
		if (tty_fd >= 0 && tcgetattr(tty_fd, &tio) == 0) {
			cfmakeraw(&tio);
			tcsetattr(tty_fd, TCSANOW, &tio);
		}
	}

	/* Enable modem GPS engine via PDAPI */
	write_str_file(GNSS_SYS_ENABLE, "1\n");

	nmea_log = fopen(NMEA_LOG_PATH, "a");
	refresh_sys_info();
	render();

	while (!stop_flag) {
		struct pollfd pfd = { .fd = tty_fd, .events = POLLIN };
		int rc = tty_fd >= 0 ? poll(&pfd, 1, 500) : (usleep(500000), 0);

		if (rc > 0 && (pfd.revents & POLLIN)) {
			ssize_t n = read(tty_fd, rbuf, sizeof(rbuf));
			ssize_t i;

			for (i = 0; i < n; i++) {
				char c = rbuf[i];
				if (c == '\r')
					continue;
				if (c == '\n') {
					linebuf[llen] = '\0';
					if (llen > 0) {
						parse_nmea(linebuf);
						if (nmea_log) {
							fprintf(nmea_log, "%s\n", linebuf);
							fflush(nmea_log);
						}
					}
					llen = 0;
				} else if (llen + 1 < sizeof(linebuf)) {
					linebuf[llen++] = c;
				}
			}
		}

		if (time(NULL) != last_draw) {
			last_draw = time(NULL);
			stamp_heartbeat();
			refresh_sys_info();
			render();
		}
	}

	if (nmea_log)
		fclose(nmea_log);
	if (tty_fd >= 0)
		close(tty_fd);
	write_str_file(GNSS_SYS_ENABLE, "0\n");
	return 0;
}
