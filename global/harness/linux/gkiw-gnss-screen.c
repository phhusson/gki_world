// SPDX-License-Identifier: GPL-2.0-only
/*
 * gkiw-gnss-screen - standalone GNSS status display for the gkiw initramfs.
 *
 * Opens the QMI LOC service on QRTR node 0, parses the NMEA stream (GGA,
 * RMC, GSA, GSV), and renders a fixed layout on the MDP3 DRM display with
 * position, fix state, satellite C/N0 bars and the latest NMEA lines.
 *
 * While running it also stamps /gkiw-field-heartbeat.  init's watchdog
 * daemon honours that stamp only when /etc/gkiw/field-heartbeat is present
 * in the initramfs, so an explicitly enabled field image stays alive while
 * this app is running and still resets if the app exits or hangs.
 *
 * Build with libqmi-glib/libqrtr-glib/glib headers (same as gkiw-gnss).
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
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#include <libqmi-glib.h>
#include <libqrtr-glib.h>
#include <gio/gio.h>

#include "gkiw-font8x16.h"

#ifndef DRM_FORMAT_XRGB8888
#define DRM_FORMAT_XRGB8888	0x34325258
#endif
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR	0
#endif

#define MAX_SATS	32
#define MAX_LINES	10
#define MAX_LINE_LEN	96

#define COL_BG		0x00081018
#define COL_BAR		0x00283240
#define COL_TEXT	0x00e4f0ff
#define COL_DIM		0x0080a0b0
#define COL_GREEN	0x0040ff70
#define COL_YELLOW	0x00ffd040
#define COL_RED		0x00ff5050
#define COL_CYAN	0x0040e0ff

static volatile sig_atomic_t stop_flag;

struct gnss_state {
	int fix_quality;
	int fix_type;
	int num_sats;
	int sats_used;
	int sats_in_view;
	double hdop, vdop, pdop;
	double lat, lon;
	char ns, ew;
	int have_pos;
	double alt;
	double speed_kmh;
	double course;
	char utc[16];
	char date[16];
	char rmc_status;

	int sat_count;
	int sat_prn[MAX_SATS];
	int sat_cn0[MAX_SATS];

	/* QMI LOC GNSS SV info (independent of NMEA GSV availability). */
	int sv_count;
	int sv_heard;
	int sv_tracked;
	float sv_best_cn0;
	int sv_reports;
	int sv_last_ms;
	int sv_system[MAX_SATS];
	int sv_prn[MAX_SATS];
	int sv_status[MAX_SATS];
	float sv_cn0[MAX_SATS];
	char sv_last_log[512];

	char lines[MAX_LINES][MAX_LINE_LEN];
	int line_count;
	int line_next;

	int last_nmea_ms;
	int dirty;

	int qmi_state;
	char qmi_msg[128];
};

struct display {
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
};

static struct gnss_state st;
static struct display dpy;
static GMainLoop *loop;
static QrtrBus *g_bus;
static QmiDevice *g_device;
static QmiClientLoc *g_loc;
static guint retry_id;
static int timeout_seconds;
static int field_opt_in;
static int field_hb_fd = -1;
static const char *dump_path;
static int sv_last_log_ms;

static int now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void write_str(const char *s)
{
	if (s)
		(void)!write(STDOUT_FILENO, s, strlen(s));
}

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int ret = ioctl(fd, req, arg);

	if (ret < 0)
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return ret;
}

/* ---------------- display ---------------- */

static void fb_px(struct display *d, int x, int y, uint32_t color)
{
	if (x < 0 || y < 0 || x >= (int)d->width || y >= (int)d->height)
		return;
	d->pixels[(size_t)y * (d->pitch / 4) + x] = color;
}

static void fb_fill_rect(struct display *d, int x0, int y0, int x1, int y1,
			 uint32_t color)
{
	int x, y;

	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 >= (int)d->width) x1 = d->width - 1;
	if (y1 >= (int)d->height) y1 = d->height - 1;
	for (y = y0; y <= y1; y++)
		for (x = x0; x <= x1; x++)
			fb_px(d, x, y, color);
}

static void fb_line(struct display *d, int x0, int y0, int x1, int y1,
		    uint32_t color, int thick)
{
	int dx = x1 - x0, dy = y1 - y0;
	int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
	int err = (dx < 0 ? -dx : dx) - (dy < 0 ? -dy : dy);
	int e2;

	for (;;) {
		int r = thick / 2;

		fb_fill_rect(d, x0 - r, y0 - r, x0 + r, y0 + r, color);
		if (x0 == x1 && y0 == y1)
			break;
		e2 = 2 * err;
		if (e2 > -dy) { err -= dy; x0 += sx; }
		if (e2 < dx) { err += dx; y0 += sy; }
	}
}

static void draw_char(struct display *d, int x, int y, char ch, int scale,
		      uint32_t color)
{
	const unsigned char *glyph;
	int row, col;

	if (ch < 32 || ch > 126)
		ch = '?';
	glyph = gkiw_font8x16[ch - 32];
	for (row = 0; row < 16; row++) {
		unsigned char bits = glyph[row];

		if (!bits)
			continue;
		for (col = 0; col < 8; col++) {
			if (!(bits & (0x80 >> col)))
				continue;
			fb_fill_rect(d, x + col * scale, y + row * scale,
				     x + col * scale + scale - 1,
				     y + row * scale + scale - 1, color);
		}
	}
}

static void draw_text(struct display *d, int x, int y, const char *s,
		      int scale, uint32_t color)
{
	int adv = 8 * scale;

	while (*s) {
		draw_char(d, x, y, *s++, scale, color);
		x += adv;
	}
}

static int display_setcrtc(struct display *d, uint32_t fb_id)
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

static void display_close(struct display *d)
{
	if (d->active && d->have_saved && d->saved_fb_id)
		display_setcrtc(d, d->saved_fb_id);
	if (d->fb_id)
		ioctl(d->fd, DRM_IOCTL_MODE_RMFB, &d->fb_id);
	if (d->handle)
		ioctl(d->fd, DRM_IOCTL_GEM_CLOSE, &d->handle);
	if (d->pixels && d->pixels != MAP_FAILED)
		munmap(d->pixels, d->size);
	if (d->fd >= 0)
		close(d->fd);
	memset(d, 0, sizeof(*d));
	d->fd = -1;
}

static int display_open(struct display *d)
{
	struct drm_mode_card_res res;
	struct drm_mode_get_connector conn;
	struct drm_mode_get_encoder enc;
	struct drm_mode_modeinfo modes[8];
	struct drm_mode_crtc cur;
	struct drm_mode_create_dumb create;
	struct drm_mode_map_dumb mapd;
	struct drm_mode_fb_cmd2 fb;
	uint32_t crtcs[8] = { 0 }, conns[8] = { 0 };
	uint32_t encoders[8] = { 0 };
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
	res.count_crtcs = 8;
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.count_connectors = 8;
	res.encoder_id_ptr = (uint64_t)(uintptr_t)encoders;
	res.count_encoders = 8;
	if (xioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &res, "getresources"))
		goto fail;

	for (i = 0; i < (int)res.count_connectors && i < 8; i++) {
		memset(&conn, 0, sizeof(conn));
		memset(modes, 0, sizeof(modes));
		conn.connector_id = conns[i];
		conn.count_modes = 8;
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
	memset(d->pixels, 0, d->size);
	if (display_setcrtc(d, d->fb_id))
		goto fail;
	d->active = 1;
	printf("display: card%d %ux%u pitch %u fb %u\n", d->card_idx,
	       d->width, d->height, d->pitch, d->fb_id);
	return 0;

fail:
	display_close(d);
	return -1;
}

/* ---------------- NMEA parsing ---------------- */

static int ends_with(const char *s, const char *suffix)
{
	size_t a = strlen(s), b = strlen(suffix);

	return a >= b && !strcmp(s + a - b, suffix);
}

static void add_line(const char *line)
{
	snprintf(st.lines[st.line_next], MAX_LINE_LEN, "%s", line);
	st.line_next = (st.line_next + 1) % MAX_LINES;
	if (st.line_count < MAX_LINES)
		st.line_count++;
}

static int split_fields(char *s, char **f, int max)
{
	int n = 0;
	char *p = s;

	f[n++] = p;
	while (*p && n < max) {
		if (*p == ',') {
			*p = 0;
			f[n++] = p + 1;
		}
		p++;
	}
	return n;
}

static double parse_coord(const char *v, const char *hemi)
{
	double raw = strtod(v, NULL);
	int deg = (int)(raw / 100.0);
	double min = raw - deg * 100.0;
	double val = deg + min / 60.0;

	if (hemi && (hemi[0] == 'S' || hemi[0] == 'W'))
		val = -val;
	return val;
}

static void copy_time(char *dst, size_t dstlen, const char *src)
{
	size_t n = 0;

	if (!src)
		return;
	while (*src && *src != '.' && n + 1 < dstlen)
		dst[n++] = *src++;
	dst[n] = 0;
	if (n >= 6) {
		/* hhmmss -> hh:mm:ss */
		char tmp[16];

		snprintf(tmp, sizeof(tmp), "%.2s:%.2s:%.2s", dst, dst + 2,
			 dst + 4);
		snprintf(dst, dstlen, "%s", tmp);
	}
}

static void parse_nmea_line(const char *raw)
{
	char buf[160];
	char *fields[32];
	char *star;
	int n, i;

	if (!raw || raw[0] != '$')
		return;
	snprintf(buf, sizeof(buf), "%s", raw);
	star = strchr(buf, '*');
	if (star)
		*star = 0;
	for (i = (int)strlen(buf) - 1;
	     i >= 0 && (buf[i] == '\r' || buf[i] == '\n'); i--)
		buf[i] = 0;

	add_line(buf);
	n = split_fields(buf, fields, 32);
	if (n < 2)
		return;
	st.last_nmea_ms = now_ms();

	if (ends_with(fields[0], "GGA") && n >= 10) {
		copy_time(st.utc, sizeof(st.utc), fields[1]);
		if (fields[2][0] && fields[4][0]) {
			st.lat = parse_coord(fields[2], fields[3]);
			st.lon = parse_coord(fields[4], fields[5]);
			st.ns = fields[3][0];
			st.ew = fields[5][0];
			st.have_pos = 1;
		}
		st.fix_quality = atoi(fields[6]);
		st.num_sats = atoi(fields[7]);
		st.hdop = atof(fields[8]);
		st.alt = atof(fields[9]);
	} else if (ends_with(fields[0], "RMC") && n >= 10) {
		copy_time(st.utc, sizeof(st.utc), fields[1]);
		st.rmc_status = fields[2][0];
		if (fields[3][0] && fields[5][0]) {
			st.lat = parse_coord(fields[3], fields[4]);
			st.lon = parse_coord(fields[5], fields[6]);
			st.ns = fields[4][0];
			st.ew = fields[6][0];
			st.have_pos = 1;
		}
		st.speed_kmh = atof(fields[7]) * 1.852;
		st.course = atof(fields[8]);
		snprintf(st.date, sizeof(st.date), "%s", fields[9]);
	} else if (ends_with(fields[0], "GSA") && n >= 18) {
		st.fix_type = atoi(fields[2]);
		st.sats_used = 0;
		for (i = 3; i <= 14 && i < n; i++)
			if (fields[i][0])
				st.sats_used++;
		st.pdop = atof(fields[15]);
		st.hdop = atof(fields[16]);
		st.vdop = atof(fields[17]);
	} else if (ends_with(fields[0], "GSV") && n >= 4) {
		int msg = atoi(fields[2]);

		st.sats_in_view = atoi(fields[3]);
		if (msg == 1)
			st.sat_count = 0;
		for (i = 4; i + 3 < n; i += 4) {
			int prn, cn0;

			if (!fields[i][0] || st.sat_count >= MAX_SATS)
				continue;
			prn = atoi(fields[i]);
			cn0 = atoi(fields[i + 3]);
			if (!prn)
				continue;
			st.sat_prn[st.sat_count] = prn;
			st.sat_cn0[st.sat_count] = cn0;
			st.sat_count++;
		}
	}
	st.dirty = 1;
}

static void nmea_cb(QmiClientLoc *client, QmiIndicationLocNmeaOutput *output,
		    gpointer user_data)
{
	const gchar *nmea = NULL;
	char buf[1024];
	char *line, *save;

	(void)client;
	(void)user_data;
	if (!qmi_indication_loc_nmea_output_get_nmea_string(output, &nmea,
							   NULL) || !nmea)
		return;
	write_str(nmea);
	snprintf(buf, sizeof(buf), "%s", nmea);
	for (line = strtok_r(buf, "\r\n", &save); line;
	     line = strtok_r(NULL, "\r\n", &save))
		parse_nmea_line(line);
}

static char sv_system_letter(int system)
{
	switch (system) {
	case QMI_LOC_SYSTEM_GPS:
		return 'G';
	case QMI_LOC_SYSTEM_GALILEO:
		return 'E';
	case QMI_LOC_SYSTEM_SBAS:
		return 'S';
	case QMI_LOC_SYSTEM_COMPASS:
		return 'B';
	case QMI_LOC_SYSTEM_GLONASS:
		return 'R';
	default:
		return '?';
	}
}

static void pos_report_cb(QmiClientLoc *client,
			  QmiIndicationLocPositionReportOutput *output,
			  gpointer user_data)
{
	static int last_status = -1;
	QmiLocSessionStatus ss = QMI_LOC_SESSION_STATUS_GENERAL_FAILURE;
	char buf[128];

	(void)client;
	(void)user_data;
	qmi_indication_loc_position_report_output_get_session_status(output,
								    &ss,
								    NULL);
	if ((int)ss != last_status) {
		snprintf(buf, sizeof(buf), "POSREP: status=%s\n",
			 qmi_loc_session_status_get_string(ss));
		write_str(buf);
		last_status = (int)ss;
		st.dirty = 1;
	}
}

static void engine_state_cb(QmiClientLoc *client,
			    QmiIndicationLocEngineStateOutput *output,
			    gpointer user_data)
{
	QmiLocEngineState state = QMI_LOC_ENGINE_STATE_OFF;
	char buf[64];

	(void)client;
	(void)user_data;
	qmi_indication_loc_engine_state_output_get_engine_state(output,
							       &state, NULL);
	snprintf(buf, sizeof(buf), "ENGSTATE: engine=%s\n",
		 state == QMI_LOC_ENGINE_STATE_ON ? "on" :
		 state == QMI_LOC_ENGINE_STATE_OFF ? "off" : "?");
	write_str(buf);
	st.dirty = 1;
}

static void sv_info_cb(QmiClientLoc *client,
		       QmiIndicationLocGnssSvInfoOutput *output,
		       gpointer user_data)
{
	GArray *list = NULL;
	guint i, n = 0;
	char line[512];
	size_t off = 0;
	int now = now_ms();

	(void)client;
	(void)user_data;
	st.sv_count = 0;
	st.sv_heard = 0;
	st.sv_tracked = 0;
	st.sv_best_cn0 = 0.0f;
	st.sv_reports++;
	st.sv_last_ms = now;

	if (qmi_indication_loc_gnss_sv_info_output_get_list(output, &list,
							      NULL) &&
	    list)
		n = list->len;
	for (i = 0; i < n && st.sv_count < MAX_SATS; i++) {
		QmiIndicationLocGnssSvInfoOutputListElement *el =
			&g_array_index(list,
				       QmiIndicationLocGnssSvInfoOutputListElement,
				       i);
		int idx = st.sv_count;
		float cn0 = 0.0f;
		int status = QMI_LOC_SATELLITE_STATUS_IDLE;

		if (el->valid_information &
		    QMI_LOC_SATELLITE_VALID_INFORMATION_PROCESS_STATUS)
			status = el->satellite_status;
		if (el->valid_information &
		    QMI_LOC_SATELLITE_VALID_INFORMATION_SIGNAL_TO_NOISE_RATIO)
			cn0 = el->signal_to_noise_ratio_bhz;
		st.sv_system[idx] = el->system;
		st.sv_prn[idx] = el->gnss_satellite_id;
		st.sv_status[idx] = status;
		st.sv_cn0[idx] = cn0;
		st.sv_count++;
		if (cn0 > 0.0f)
			st.sv_heard++;
		if (status == QMI_LOC_SATELLITE_STATUS_TRACKING)
			st.sv_tracked++;
		if (cn0 > st.sv_best_cn0)
			st.sv_best_cn0 = cn0;
	}
	off = snprintf(line, sizeof(line),
		       "SVINFO: det=%d heard=%d track=%d best=%.1f",
		       st.sv_count, st.sv_heard, st.sv_tracked,
		       (double)st.sv_best_cn0);
	for (i = 0; i < (guint)st.sv_count && off < sizeof(line) - 16; i++) {
		char letter = sv_system_letter(st.sv_system[i]);
		char stch = st.sv_status[i] == QMI_LOC_SATELLITE_STATUS_TRACKING ?
			    'T' : st.sv_status[i] == QMI_LOC_SATELLITE_STATUS_SEARCHING ?
			    'S' : 'I';

		off += snprintf(line + off, sizeof(line) - off,
				" %c%02d:%.0f%c", letter, st.sv_prn[i],
				(double)st.sv_cn0[i], stch);
	}
	if (strcmp(line, st.sv_last_log) ||
	    now - sv_last_log_ms >= 5000) {
		write_str(line);
		write_str("\n");
		snprintf(st.sv_last_log, sizeof(st.sv_last_log), "%s", line);
		sv_last_log_ms = now;
	}
	st.dirty = 1;
}

/* ---------------- QMI LOC ---------------- */

static void qmi_clear(void)
{
	if (g_loc) {
		g_object_unref(g_loc);
		g_loc = NULL;
	}
	if (g_device) {
		g_object_unref(g_device);
		g_device = NULL;
	}
	if (g_bus) {
		g_object_unref(g_bus);
		g_bus = NULL;
	}
}

static void qmi_retry(void);

static gboolean retry_cb(gpointer data)
{
	(void)data;
	retry_id = 0;
	qmi_retry();
	return G_SOURCE_REMOVE;
}

static void schedule_retry(const char *why)
{
	qmi_clear();
	st.qmi_state = 0;
	snprintf(st.qmi_msg, sizeof(st.qmi_msg), "%s", why);
	st.dirty = 1;
	printf("qmi: %s (retrying)\n", why);
	fflush(stdout);
	if (!retry_id)
		retry_id = g_timeout_add_seconds(2, retry_cb, NULL);
}

static void start_ready(QmiClientLoc *client, GAsyncResult *res,
			gpointer user_data)
{
	GError *error = NULL;
	QmiMessageLocStartOutput *out =
		qmi_client_loc_start_finish(client, res, &error);

	(void)user_data;
	if (!out) {
		schedule_retry(error ? error->message : "start failed");
		g_clear_error(&error);
		return;
	}
	if (!qmi_message_loc_start_output_get_result(out, &error)) {
		char msg[96];

		snprintf(msg, sizeof(msg), "LOC start: %s",
			 error ? error->message : "failed");
		qmi_message_loc_start_output_unref(out);
		schedule_retry(msg);
		g_clear_error(&error);
		return;
	}
	qmi_message_loc_start_output_unref(out);
	st.qmi_state = 2;
	snprintf(st.qmi_msg, sizeof(st.qmi_msg), "LOC started");
	st.dirty = 1;
	printf("LOC started\n");
	fflush(stdout);
}

static void start_loc_session(QmiClientLoc *client)
{
	QmiMessageLocStartInput *input = qmi_message_loc_start_input_new();

	qmi_message_loc_start_input_set_session_id(input, 0, NULL);
	qmi_message_loc_start_input_set_intermediate_report_state(
		input, QMI_LOC_INTERMEDIATE_REPORT_STATE_ENABLE, NULL);
	qmi_message_loc_start_input_set_minimum_interval_between_position_reports(
		input, 1000, NULL);
	qmi_message_loc_start_input_set_fix_recurrence_type(
		input, QMI_LOC_FIX_RECURRENCE_TYPE_REQUEST_PERIODIC_FIXES, NULL);
	qmi_client_loc_start(client, input, 10, NULL,
			     (GAsyncReadyCallback)start_ready, NULL);
	qmi_message_loc_start_input_unref(input);
}

static void set_nmea_types_ready(QmiClientLoc *client, GAsyncResult *res,
				 gpointer user_data)
{
	GError *error = NULL;
	QmiMessageLocSetNmeaTypesOutput *out =
		qmi_client_loc_set_nmea_types_finish(client, res, &error);

	(void)user_data;
	if (!out) {
		printf("set NMEA types failed: %s\n",
		       error ? error->message : "unknown");
	} else if (!qmi_message_loc_set_nmea_types_output_get_result(out,
								      &error)) {
		printf("set NMEA types rejected: %s\n",
		       error ? error->message : "unknown");
		qmi_message_loc_set_nmea_types_output_unref(out);
	} else {
		qmi_message_loc_set_nmea_types_output_unref(out);
		printf("NMEA types incl GSV set\n");
	}
	fflush(stdout);
	g_clear_error(&error);
	start_loc_session(client);
}

static void register_events_ready(QmiClientLoc *client, GAsyncResult *res,
				  gpointer user_data)
{
	GError *error = NULL;
	QmiMessageLocRegisterEventsOutput *out =
		qmi_client_loc_register_events_finish(client, res, &error);
	QmiMessageLocSetNmeaTypesInput *nt;
	QmiLocNmeaType nmea_mask;

	(void)user_data;
	if (!out) {
		schedule_retry(error ? error->message : "register failed");
		g_clear_error(&error);
		return;
	}
	if (!qmi_message_loc_register_events_output_get_result(out, &error)) {
		char msg[96];

		snprintf(msg, sizeof(msg), "LOC register: %s",
			 error ? error->message : "failed");
		qmi_message_loc_register_events_output_unref(out);
		schedule_retry(msg);
		g_clear_error(&error);
		return;
	}
	qmi_message_loc_register_events_output_unref(out);
	printf("LOC events registered\n");
	fflush(stdout);
	g_signal_connect(client, "nmea", G_CALLBACK(nmea_cb), NULL);
	g_signal_connect(client, "gnss-sv-info", G_CALLBACK(sv_info_cb),
			 NULL);
	g_signal_connect(client, "engine-state",
			 G_CALLBACK(engine_state_cb), NULL);
	g_signal_connect(client, "position-report",
			 G_CALLBACK(pos_report_cb), NULL);

	nmea_mask = (QmiLocNmeaType)
		(QMI_LOC_NMEA_TYPE_GGA | QMI_LOC_NMEA_TYPE_RMC |
		 QMI_LOC_NMEA_TYPE_GSV | QMI_LOC_NMEA_TYPE_GSA |
		 QMI_LOC_NMEA_TYPE_VTG | QMI_LOC_NMEA_TYPE_PQXFI);
	nt = qmi_message_loc_set_nmea_types_input_new();
	qmi_message_loc_set_nmea_types_input_set_nmea_types(nt, nmea_mask,
							    NULL);
	qmi_client_loc_set_nmea_types(
		client, nt, 10, NULL,
		(GAsyncReadyCallback)set_nmea_types_ready, NULL);
	qmi_message_loc_set_nmea_types_input_unref(nt);
}

static void client_ready(QmiDevice *device, GAsyncResult *res,
			 gpointer user_data)
{
	GError *error = NULL;
	QmiClient *client = qmi_device_allocate_client_finish(device, res,
							      &error);
	QmiMessageLocRegisterEventsInput *re;

	(void)user_data;
	if (!client) {
		schedule_retry(error ? error->message : "client failed");
		g_clear_error(&error);
		return;
	}
	g_loc = QMI_CLIENT_LOC(client);
	re = qmi_message_loc_register_events_input_new();
	qmi_message_loc_register_events_input_set_event_registration_mask(
		re,
		(QmiLocEventRegistrationFlag)
		(QMI_LOC_EVENT_REGISTRATION_FLAG_POSITION_REPORT |
		 QMI_LOC_EVENT_REGISTRATION_FLAG_NMEA |
		 QMI_LOC_EVENT_REGISTRATION_FLAG_GNSS_SATELLITE_INFO |
		 QMI_LOC_EVENT_REGISTRATION_FLAG_ENGINE_STATE),
		NULL);
	qmi_client_loc_register_events(g_loc, re, 10, NULL,
				       (GAsyncReadyCallback)register_events_ready,
				       NULL);
	qmi_message_loc_register_events_input_unref(re);
}

static void device_open_ready(QmiDevice *device, GAsyncResult *res,
			      gpointer user_data)
{
	GError *error = NULL;

	(void)user_data;
	if (!qmi_device_open_finish(device, res, &error)) {
		schedule_retry(error ? error->message : "open failed");
		g_clear_error(&error);
		return;
	}
	qmi_device_allocate_client(device, QMI_SERVICE_LOC, QMI_CID_NONE, 10,
				   NULL, (GAsyncReadyCallback)client_ready,
				   NULL);
}

static void device_new_ready(QrtrNode *node, GAsyncResult *res,
			     gpointer user_data)
{
	GError *error = NULL;
	QmiDevice *device = qmi_device_new_from_node_finish(res, &error);

	(void)node;
	(void)user_data;
	if (!device) {
		schedule_retry(error ? error->message : "device failed");
		g_clear_error(&error);
		return;
	}
	g_device = device;
	qmi_device_open(device, QMI_DEVICE_OPEN_FLAGS_EXPECT_INDICATIONS, 15,
			NULL, (GAsyncReadyCallback)device_open_ready, NULL);
}

static void bus_new_ready(QrtrBus *bus, GAsyncResult *res, gpointer user_data)
{
	GError *error = NULL;
	QrtrBus *b = qrtr_bus_new_finish(res, &error);
	QrtrNode *node;

	(void)bus;
	(void)user_data;
	if (!b) {
		schedule_retry(error ? error->message : "qrtr bus failed");
		g_clear_error(&error);
		return;
	}
	g_bus = b;
	node = qrtr_bus_peek_node(b, 0);
	if (!node) {
		schedule_retry("qrtr node 0 not found");
		return;
	}
	qmi_device_new_from_node(node, NULL,
				 (GAsyncReadyCallback)device_new_ready, NULL);
}

static void qmi_retry(void)
{
	st.qmi_state = 1;
	snprintf(st.qmi_msg, sizeof(st.qmi_msg), "Waiting for modem LOC...");
	st.dirty = 1;
	qrtr_bus_new(1000, NULL, (GAsyncReadyCallback)bus_new_ready, NULL);
}

/* ---------------- field heartbeat + rendering ---------------- */

static void field_heartbeat_tick(void)
{
	if (field_hb_fd < 0)
		field_hb_fd = open("/gkiw-field-heartbeat",
				   O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	if (field_hb_fd >= 0)
		futimens(field_hb_fd, NULL);
}

static void draw_bar(struct display *d, int x, int y0, int y1,
		     uint32_t color)
{
	fb_fill_rect(d, x, y0, x + 12, y1, color);
}

static void dump_screen(const char *path)
{
	char hdr[64];
	size_t len = (size_t)dpy.width * dpy.height * 3;
	unsigned char *rgb, *p;
	uint32_t x, y;
	int fd, hlen;

	rgb = malloc(len);
	if (!rgb)
		return;
	p = rgb;
	for (y = 0; y < dpy.height; y++) {
		uint32_t *row = dpy.pixels + (size_t)y * (dpy.pitch / 4);

		for (x = 0; x < dpy.width; x++) {
			uint32_t c = row[x];

			*p++ = (c >> 16) & 0xff;
			*p++ = (c >> 8) & 0xff;
			*p++ = c & 0xff;
		}
	}
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd >= 0) {
		hlen = snprintf(hdr, sizeof(hdr), "P6\n%u %u\n255\n",
				dpy.width, dpy.height);
		if (write(fd, hdr, hlen) == hlen)
			(void)!write(fd, rgb, len);
		close(fd);
	}
	free(rgb);
}

static void draw_screen(void)
{
	char buf[128];
	const char *status, *qmi;
	uint32_t color;
	int have_fix, i, x, y;
	int now = now_ms();

	fb_fill_rect(&dpy, 0, 0, dpy.width - 1, dpy.height - 1, COL_BG);
	fb_fill_rect(&dpy, 0, 0, dpy.width - 1, 84, 0x00182630);
	draw_text(&dpy, 24, 18, "GNSS MONITOR", 4, COL_TEXT);
	if (field_opt_in) {
		draw_text(&dpy, dpy.width - 184, 30, "FIELD HB",
			  2, COL_GREEN);
	} else {
		draw_text(&dpy, dpy.width - 184, 30, "USB HB", 2, COL_DIM);
	}
	fb_line(&dpy, 0, 86, dpy.width - 1, 86, COL_DIM, 2);

	have_fix = (st.fix_quality > 0) && (st.rmc_status != 'V');
	if (have_fix) {
		if (st.fix_type >= 3) {
			status = "3D FIX";
			color = COL_GREEN;
		} else if (st.fix_type == 2) {
			status = "2D FIX";
			color = COL_YELLOW;
		} else {
			status = "FIX";
			color = COL_GREEN;
		}
	} else {
		status = "NO FIX";
		color = COL_YELLOW;
	}
	draw_text(&dpy, 24, 110, status, 4, color);

	qmi = st.qmi_state == 2 ? "LOC ready" : st.qmi_msg;
	draw_text(&dpy, 330, 130, qmi, 2, COL_DIM);

	snprintf(buf, sizeof(buf), "Sat used %02d   view %02d   HDOP %.1f",
		 st.sats_used ? st.sats_used : st.num_sats,
		 st.sats_in_view ? st.sats_in_view : st.sv_count, st.hdop);
	draw_text(&dpy, 24, 196, buf, 2, COL_TEXT);
	snprintf(buf, sizeof(buf), "Alt %6.1f m  Speed %5.1f km/h  Crs %5.1f",
		 st.alt, st.speed_kmh, st.course);
	draw_text(&dpy, 24, 234, buf, 2, COL_TEXT);

	if (st.have_pos) {
		snprintf(buf, sizeof(buf), "Lat: %11.6f %c",
			 st.lat < 0 ? -st.lat : st.lat, st.ns ? st.ns : '?');
		draw_text(&dpy, 24, 292, buf, 3, COL_CYAN);
		snprintf(buf, sizeof(buf), "Lon: %11.6f %c",
			 st.lon < 0 ? -st.lon : st.lon, st.ew ? st.ew : '?');
		draw_text(&dpy, 24, 352, buf, 3, COL_CYAN);
	} else {
		draw_text(&dpy, 24, 292, "Lat: ---", 3, COL_DIM);
		draw_text(&dpy, 24, 352, "Lon: ---", 3, COL_DIM);
	}
	{
		char utc_buf[16] = "--:--:--", date_buf[16] = "--/--/--";

		if (st.utc[0]) {
			snprintf(utc_buf, sizeof(utc_buf), "%s", st.utc);
			snprintf(date_buf, sizeof(date_buf), "%s",
				 st.date[0] ? st.date : "--/--/--");
		} else {
			time_t t = time(NULL);
			struct tm tm;

			/* Show the NTP-synced system UTC even before a fix. */
			if (gmtime_r(&t, &tm)) {
				strftime(utc_buf, sizeof(utc_buf),
					 "%H:%M:%S", &tm);
				strftime(date_buf, sizeof(date_buf),
					 "%Y-%m-%d", &tm);
			}
		}
		snprintf(buf, sizeof(buf), "UTC %s   Date %s", utc_buf,
			 date_buf);
	}
	draw_text(&dpy, 24, 426, buf, 2, COL_TEXT);
	snprintf(buf, sizeof(buf), "PDOP %.1f   VDOP %.1f   Age %.1fs",
		 st.pdop, st.vdop,
		 st.last_nmea_ms ?
		 (now - st.last_nmea_ms) / 1000.0 + 0.0001 : 0.0);
	draw_text(&dpy, 24, 464, buf, 2, COL_DIM);

	draw_text(&dpy, 24, 522, "Satellites (C/N0)", 2, COL_TEXT);
	/* baseline + bars (prefer QMI SV info when available) */
	y = 806;
	fb_line(&dpy, 24, y, dpy.width - 24, y, COL_DIM, 2);
	y -= 1;
	if (st.sv_count > 0) {
		for (i = 0; i < st.sv_count && i < 24; i++) {
			int cn0 = (int)(st.sv_cn0[i] + 0.5f);
			int h = cn0 * 3;
			uint32_t bc = cn0 >= 35 ? COL_GREEN :
				      cn0 >= 20 ? COL_YELLOW : COL_RED;
			char prn[8];

			if (h > 220)
				h = 220;
			if (h > 0) {
				draw_bar(&dpy, 28 + i * 28, y - h, y, bc);
			}
			snprintf(prn, sizeof(prn), "%c%02d",
				 sv_system_letter(st.sv_system[i]),
				 st.sv_prn[i]);
			draw_text(&dpy, 28 + i * 28, y + 8, prn, 1,
				  st.sv_status[i] ==
				  QMI_LOC_SATELLITE_STATUS_TRACKING ?
				  COL_GREEN : COL_DIM);
		}
	} else {
		for (i = 0; i < st.sat_count && i < 24; i++) {
			int cn0 = st.sat_cn0[i];
			int h = cn0 * 3;
			uint32_t bc = cn0 >= 35 ? COL_GREEN :
				      cn0 >= 20 ? COL_YELLOW : COL_RED;

			if (h > 220)
				h = 220;
			if (h > 0) {
				draw_bar(&dpy, 28 + i * 28, y - h, y, bc);
			}
			snprintf(buf, sizeof(buf), "%02d", st.sat_prn[i]);
			draw_text(&dpy, 28 + i * 28, y + 8, buf, 1,
				  COL_DIM);
		}
	}

	draw_text(&dpy, 24, 850, "NMEA", 2, COL_DIM);
	x = 24;
	for (i = 0; i < st.line_count; i++) {
		int idx = (st.line_next - st.line_count + i + MAX_LINES) %
			  MAX_LINES;
		char line[MAX_LINE_LEN];

		snprintf(line, sizeof(line), "%.86s", st.lines[idx]);
		draw_text(&dpy, x, 888 + i * 18, line, 1, COL_DIM);
	}
	snprintf(buf, sizeof(buf),
		 "SV info: det %02d  heard %02d  track %02d  best %4.1f dBHz",
		 st.sv_count, st.sv_heard, st.sv_tracked,
		 (double)st.sv_best_cn0);
	draw_text(&dpy, 24, 1096, buf, 2,
		  st.sv_count ? COL_CYAN : COL_DIM);
	if (st.sv_reports)
		snprintf(buf, sizeof(buf), "SV reports %d  last %.1fs ago",
			 st.sv_reports,
			 st.sv_last_ms ?
			 (now - st.sv_last_ms) / 1000.0 : 0.0);
	else
		snprintf(buf, sizeof(buf), "SV reports 0 (waiting for indication)");
	draw_text(&dpy, 24, 1132, buf, 2, COL_DIM);
	snprintf(buf, sizeof(buf), "field heartbeat: %s",
		 field_opt_in ? "ARMED (app alive)" : "not enabled");
	draw_text(&dpy, 24, dpy.height - 36, buf, 2, COL_DIM);
	if (dump_path)
		dump_screen(dump_path);
	st.dirty = 0;
}

static gboolean ui_tick(gpointer data)
{
	static int last_draw;
	int now;

	(void)data;
	field_heartbeat_tick();
	if (stop_flag) {
		g_main_loop_quit(loop);
		return G_SOURCE_REMOVE;
	}
	now = now_ms();
	if (!dpy.active)
		return G_SOURCE_CONTINUE;
	if (st.dirty || now - last_draw >= 1000) {
		draw_screen();
		last_draw = now;
	}
	return G_SOURCE_CONTINUE;
}

static void on_signal(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static gboolean timeout_cb(gpointer data)
{
	(void)data;
	stop_flag = 1;
	return G_SOURCE_CONTINUE;
}

int main(int argc, char **argv)
{
	int i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	memset(&st, 0, sizeof(st));
	memset(&dpy, 0, sizeof(dpy));
	dpy.fd = -1;
	snprintf(st.qmi_msg, sizeof(st.qmi_msg), "Starting GNSS...");
	field_opt_in = access("/etc/gkiw/field-heartbeat", R_OK) == 0;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-t") && i + 1 < argc) {
			timeout_seconds = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-d") && i + 1 < argc) {
			dump_path = argv[++i];
		} else if (!strcmp(argv[i], "-h") ||
			   !strcmp(argv[i], "--help")) {
			fprintf(stderr, "usage: %s [-t seconds] [-d ppm]\n",
				argv[0]);
			return 0;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);

	field_heartbeat_tick();
	if (display_open(&dpy) < 0)
		fprintf(stderr, "display unavailable; logging to stdout only\n");
	else
		draw_screen();

	loop = g_main_loop_new(NULL, FALSE);
	qmi_retry();
	g_timeout_add(250, ui_tick, NULL);
	if (timeout_seconds > 0)
		g_timeout_add_seconds(timeout_seconds, timeout_cb, NULL);
	g_main_loop_run(loop);

	if (retry_id)
		g_source_remove(retry_id);
	qmi_clear();
	display_close(&dpy);
	if (field_hb_fd >= 0)
		close(field_hb_fd);
	if (loop)
		g_main_loop_unref(loop);
	return 0;
}
