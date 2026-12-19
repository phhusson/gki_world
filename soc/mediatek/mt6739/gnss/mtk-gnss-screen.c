// SPDX-License-Identifier: GPL-2.0-only
/*
 * mtk-gnss-screen - standalone DRM/KMS GNSS field-mode viewer (NMEA stdin).
 *
 * Reads NMEA-0183 sentences ($GNGGA, $GNRMC, $GPGSA, $GPGSV, $GLGSV, $PMTKAGC)
 * from stdin (piped from mtk-gnss), renders live fix state, position, RF AGC,
 * satellite C/N0 bars and recent NMEA lines onto the KMS DRM display, and
 * tees raw NMEA to an optional log file.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#include "../../../../global/harness/linux/gkiw-font8x16.h"

#ifndef DRM_FORMAT_XRGB8888
#define DRM_FORMAT_XRGB8888 0x34325258
#endif

#define MAX_SATS     32
#define MAX_LINES    8
#define MAX_LINE_LEN 96

#define COL_BG       0x00081018
#define COL_HDR      0x00142840
#define COL_BAR_BG   0x00202c38
#define COL_TEXT     0x00e8f4ff
#define COL_DIM      0x0080a0b8
#define COL_GREEN    0x0040ff70
#define COL_YELLOW   0x00ffd040
#define COL_RED      0x00ff5050
#define COL_CYAN     0x0040e0ff

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) { (void)sig; g_stop = 1; }

struct sat_info {
    int prn;
    int el;
    int az;
    int cn0;
    int is_glo;
};

struct gnss_state {
    int fix_quality;
    int fix_type;
    int sats_used;
    double hdop, pdop, vdop;
    double lat, lon, alt;
    char ns, ew;
    char rmc_status;
    int have_pos;
    char utc[16];
    char date[16];

    /* AGC telemetry from $PMTKAGC */
    int agc_i1, agc_q1, agc_i2, agc_q2, agc_jam, agc_gain;
    int have_agc;

    /* Satellites from $GPGSV / $GLGSV */
    struct sat_info gps_sats[MAX_SATS];
    int gps_count;
    struct sat_info glo_sats[MAX_SATS];
    int glo_count;

    char lines[MAX_LINES][MAX_LINE_LEN];
    int line_count;
    int line_next;
    int epoch_cnt;
    int dirty;
};

struct display {
    int fd;
    uint32_t crtc_id;
    uint32_t connector_id;
    struct drm_mode_modeinfo mode;
    uint32_t handle;
    uint32_t fb_id;
    uint32_t pitch;
    uint32_t size;
    uint32_t width;
    uint32_t height;
    uint32_t *pixels;
};

static void fb_px(struct display *d, int x, int y, uint32_t c) {
    if (x < 0 || y < 0 || x >= (int)d->width || y >= (int)d->height) return;
    d->pixels[(size_t)y * (d->pitch / 4) + x] = c;
}

static void fb_rect(struct display *d, int x0, int y0, int x1, int y1, uint32_t c) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= (int)d->width) x1 = (int)d->width - 1;
    if (y1 >= (int)d->height) y1 = (int)d->height - 1;
    for (int y = y0; y <= y1; y++) {
        uint32_t *row = d->pixels + (size_t)y * (d->pitch / 4);
        for (int x = x0; x <= x1; x++)
            row[x] = c;
    }
}

static void draw_char(struct display *d, int x, int y, char ch, int scale, uint32_t c) {
    if (ch < 32 || ch > 126) ch = '?';
    const unsigned char *glyph = gkiw_font8x16[ch - 32];
    for (int r = 0; r < 16; r++) {
        unsigned char bits = glyph[r];
        if (!bits) continue;
        for (int col = 0; col < 8; col++) {
            if (!(bits & (0x80 >> col))) continue;
            if (scale == 1)
                fb_px(d, x + col, y + r, c);
            else
                fb_rect(d, x + col * scale, y + r * scale,
                        x + col * scale + scale - 1, y + r * scale + scale - 1, c);
        }
    }
}

static void draw_text(struct display *d, int x, int y, const char *s, int scale, uint32_t c) {
    int adv = 8 * scale;
    while (*s && x < (int)d->width) {
        draw_char(d, x, y, *s++, scale, c);
        x += adv;
    }
}

static int display_open(struct display *d) {
    memset(d, 0, sizeof(*d));
    d->fd = -1;

    for (int card = 0; card < 8; card++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/dri/card%d", card);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;

        struct drm_mode_card_res res = {0};
        uint32_t crtcs[8] = {0}, conns[8] = {0}, encs[8] = {0};
        res.crtc_id_ptr = (uintptr_t)crtcs; res.count_crtcs = 8;
        res.connector_id_ptr = (uintptr_t)conns; res.count_connectors = 8;
        res.encoder_id_ptr = (uintptr_t)encs; res.count_encoders = 8;
        if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0 ||
            res.count_connectors == 0 || res.count_crtcs == 0) {
            close(fd);
            continue;
        }

        struct drm_mode_get_connector conn = {0};
        struct drm_mode_modeinfo modes[8];
        uint32_t conn_encs[8] = {0};
        conn.connector_id = conns[0];
        /* First call with count_modes=0 triggers kernel fill_modes() probe */
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0 || conn.count_modes == 0) {
            close(fd);
            continue;
        }
        if (conn.count_modes > 8) conn.count_modes = 8;
        if (conn.count_encoders > 8) conn.count_encoders = 8;
        conn.count_props = 0;
        conn.modes_ptr = (uintptr_t)modes;
        conn.encoders_ptr = (uintptr_t)conn_encs;
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0 || conn.count_modes == 0) {
            close(fd);
            continue;
        }

        d->fd = fd;
        d->connector_id = conns[0];
        d->crtc_id = crtcs[0];
        d->mode = modes[0];
        d->width = d->mode.hdisplay;
        d->height = d->mode.vdisplay;

        struct drm_mode_create_dumb cre = {0};
        cre.width = d->width; cre.height = d->height; cre.bpp = 32;
        if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cre) < 0) { fprintf(stderr, "%s create_dumb: %s\n", path, strerror(errno)); close(fd); d->fd = -1; continue; }
        d->handle = cre.handle; d->pitch = cre.pitch; d->size = cre.size;

        struct drm_mode_fb_cmd2 fb = {0};
        fb.width = d->width; fb.height = d->height;
        fb.pixel_format = DRM_FORMAT_XRGB8888;
        fb.handles[0] = d->handle; fb.pitches[0] = d->pitch;
        if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) { fprintf(stderr, "%s addfb2: %s\n", path, strerror(errno)); close(fd); d->fd = -1; continue; }
        d->fb_id = fb.fb_id;

        struct drm_mode_map_dumb mapd = {0};
        mapd.handle = d->handle;
        if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mapd) < 0) { fprintf(stderr, "%s map_dumb: %s\n", path, strerror(errno)); close(fd); d->fd = -1; continue; }
        d->pixels = mmap(NULL, d->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mapd.offset);
        if (d->pixels == MAP_FAILED) { fprintf(stderr, "%s mmap: %s\n", path, strerror(errno)); close(fd); d->fd = -1; continue; }

        struct drm_mode_crtc crtc = {0};
        crtc.crtc_id = d->crtc_id;
        crtc.fb_id = d->fb_id;
        crtc.set_connectors_ptr = (uintptr_t)&d->connector_id;
        crtc.count_connectors = 1;
        crtc.mode = d->mode;
        crtc.mode_valid = 1;
        if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0)
            fprintf(stderr, "%s setcrtc: %s\n", path, strerror(errno));

        fprintf(stderr, "[SCREEN] Opened %s (%ux%u pitch=%u)\n", path, d->width, d->height, d->pitch);
        return 0;
    }
    return -ENODEV;
}

static void display_flush(struct display *d) {
    struct drm_mode_crtc crtc = {0};
    crtc.crtc_id = d->crtc_id;
    crtc.fb_id = d->fb_id;
    crtc.set_connectors_ptr = (uintptr_t)&d->connector_id;
    crtc.count_connectors = 1;
    crtc.mode = d->mode;
    crtc.mode_valid = 1;
    ioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
}

static void display_close(struct display *d) {
    if (d->pixels && d->pixels != MAP_FAILED) munmap(d->pixels, d->size);
    if (d->fb_id) ioctl(d->fd, DRM_IOCTL_MODE_RMFB, &d->fb_id);
    if (d->handle) ioctl(d->fd, DRM_IOCTL_GEM_CLOSE, &d->handle);
    if (d->fd >= 0) close(d->fd);
}

/* ---------------- NMEA parser ---------------- */

static int split_csv(char *s, char *fields[], int maxf) {
    int n = 0;
    char *star = strchr(s, '*');
    if (star) *star = '\0';
    while (n < maxf) {
        fields[n++] = s;
        char *c = strchr(s, ',');
        if (!c) break;
        *c = '\0';
        s = c + 1;
    }
    return n;
}

static double nmea_to_deg(const char *s, char hemi) {
    double v = atof(s);
    int d = (int)(v / 100.0);
    double m = v - d * 100.0;
    double deg = d + m / 60.0;
    if (hemi == 'S' || hemi == 'W') deg = -deg;
    return deg;
}

static void parse_nmea(struct gnss_state *st, const char *raw) {
    char buf[256];
    strncpy(buf, raw, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    char *nl = strpbrk(buf, "\r\n");
    if (nl) *nl = '\0';
    if (buf[0] != '$') return;

    /* Save rolling NMEA log */
    snprintf(st->lines[st->line_next], MAX_LINE_LEN, "%.*s", MAX_LINE_LEN - 1, buf);
    st->line_next = (st->line_next + 1) % MAX_LINES;
    if (st->line_count < MAX_LINES) st->line_count++;

    char *f[24];
    int nf = split_csv(buf + 1, f, 24);
    if (nf < 2) return;

    if (!strcmp(f[0] + 2, "GGA") && nf >= 10) {
        if (strlen(f[1]) >= 6)
            snprintf(st->utc, sizeof(st->utc), "%.2s:%.2s:%.2s", f[1], f[1] + 2, f[1] + 4);
        st->fix_quality = atoi(f[6]);
        st->sats_used = atoi(f[7]);
        if (f[8][0]) st->hdop = atof(f[8]);
        if (f[9][0]) st->alt = atof(f[9]);
        if (st->fix_quality > 0 && f[2][0] && f[4][0]) {
            st->ns = f[3][0] ? f[3][0] : 'N';
            st->ew = f[5][0] ? f[5][0] : 'E';
            st->lat = nmea_to_deg(f[2], st->ns);
            st->lon = nmea_to_deg(f[4], st->ew);
            st->have_pos = 1;
        }
        st->epoch_cnt++;
        st->dirty = 1;
    } else if (!strcmp(f[0] + 2, "RMC") && nf >= 10) {
        st->rmc_status = f[2][0] ? f[2][0] : 'V';
        if (strlen(f[9]) >= 6)
            snprintf(st->date, sizeof(st->date), "20%.2s-%.2s-%.2s", f[9] + 4, f[9] + 2, f[9]);
        st->dirty = 1;
    } else if (!strcmp(f[0] + 2, "GSA") && nf >= 17) {
        st->fix_type = atoi(f[2]);
        if (f[15][0]) st->pdop = atof(f[15]);
        if (f[16][0]) st->hdop = atof(f[16]);
        if (nf > 17 && f[17][0]) st->vdop = atof(f[17]);
        st->dirty = 1;
    } else if ((!strcmp(f[0], "GPGSV") || !strcmp(f[0], "GLGSV")) && nf >= 4) {
        int is_glo = (!strcmp(f[0], "GLGSV"));
        int msg_num = atoi(f[2]);
        struct sat_info *arr = is_glo ? st->glo_sats : st->gps_sats;
        int *cnt = is_glo ? &st->glo_count : &st->gps_count;
        if (msg_num == 1) *cnt = 0;
        for (int i = 4; i + 3 < nf && *cnt < MAX_SATS; i += 4) {
            if (!f[i][0]) continue;
            struct sat_info *s = &arr[(*cnt)++];
            s->prn = atoi(f[i]);
            s->el = atoi(f[i + 1]);
            s->az = atoi(f[i + 2]);
            s->cn0 = atoi(f[i + 3]);
            s->is_glo = is_glo;
        }
        st->dirty = 1;
    } else if (!strcmp(f[0], "PMTKAGC") && nf >= 8) {
        st->agc_i1 = atoi(f[2]);
        st->agc_q1 = atoi(f[3]);
        st->agc_i2 = atoi(f[4]);
        st->agc_q2 = atoi(f[5]);
        st->agc_jam = atoi(f[6]);
        st->agc_gain = atoi(f[7]);
        st->have_agc = 1;
        st->dirty = 1;
    }
}

/* ---------------- Renderer ---------------- */

static void draw_screen(struct display *d, const struct gnss_state *st) {
    int W = (int)d->width, H = (int)d->height;
    int sc = (W >= 460) ? 2 : 1;
    int lh = 16 * sc + 4;
    int pad = 6 * sc;
    int y = 0;
    char line[128];

    fb_rect(d, 0, 0, W - 1, H - 1, COL_BG);

    /* Top banner */
    fb_rect(d, 0, 0, W - 1, lh + 4, COL_HDR);
    static const char spin[] = "|/-\\";
    snprintf(line, sizeof(line), "MT6739 GNSS %c %s",
             spin[st->epoch_cnt & 3], st->utc[0] ? st->utc : "--:--:--");
    draw_text(d, pad, 4, line, sc, COL_CYAN);
    y = lh + 8;

    /* Fix badge */
    const char *fix_str = (st->fix_quality > 0) ? "3D FIX" : "SEARCHING";
    uint32_t fix_col = (st->fix_quality > 0) ? COL_GREEN : COL_YELLOW;
    snprintf(line, sizeof(line), "FIX: %-9s SATS:%d/%d",
             fix_str, st->sats_used, st->gps_count + st->glo_count);
    draw_text(d, pad, y, line, sc, fix_col);
    y += lh;

    /* Position */
    if (st->have_pos) {
        snprintf(line, sizeof(line), "LAT: %+10.6f", st->lat);
        draw_text(d, pad, y, line, sc, COL_GREEN); y += lh;
        snprintf(line, sizeof(line), "LON: %+10.6f", st->lon);
        draw_text(d, pad, y, line, sc, COL_GREEN); y += lh;
        snprintf(line, sizeof(line), "ALT: %6.1fm HDOP:%.1f", st->alt, st->hdop);
        draw_text(d, pad, y, line, sc, COL_TEXT); y += lh;
    } else {
        snprintf(line, sizeof(line), "LAT: ---.------ (no fix)");
        draw_text(d, pad, y, line, sc, COL_DIM); y += lh;
        snprintf(line, sizeof(line), "LON: ---.------ %s", st->date[0] ? st->date : "");
        draw_text(d, pad, y, line, sc, COL_DIM); y += lh;
    }

    /* RF AGC */
    if (st->have_agc) {
        snprintf(line, sizeof(line), "AGC:%d/%d %d/%d G%d",
                 st->agc_i1, st->agc_q1, st->agc_i2, st->agc_q2, st->agc_gain);
        draw_text(d, pad, y, line, sc, COL_TEXT);
        y += lh;
    }

    /* Divider */
    fb_rect(d, pad, y, W - pad, y + 1, COL_BAR_BG);
    y += 6;

    /* Satellite C/N0 bars (GPS + GLONASS) */
    int total_sats = st->gps_count + st->glo_count;
    snprintf(line, sizeof(line), "SV C/N0 (GPS:%d GLO:%d)", st->gps_count, st->glo_count);
    draw_text(d, pad, y, line, sc, COL_CYAN);
    y += lh;

    int bar_h = (H - y > 180) ? 90 : 56;
    int bar_y0 = y;
    int bar_y1 = y + bar_h;
    fb_rect(d, pad, bar_y0, W - pad, bar_y1, COL_BAR_BG);

    int max_bars = (total_sats > 12) ? total_sats : 12;
    if (max_bars > 16) max_bars = 16;
    int slot_w = (W - 2 * pad) / max_bars;
    if (slot_w < 8) slot_w = 8;

    int drawn = 0;
    for (int pass = 0; pass < 2; pass++) {
        const struct sat_info *arr = (pass == 0) ? st->gps_sats : st->glo_sats;
        int cnt = (pass == 0) ? st->gps_count : st->glo_count;
        for (int i = 0; i < cnt && drawn < max_bars; i++, drawn++) {
            int cn0 = arr[i].cn0;
            if (cn0 > 50) cn0 = 50;
            int bh = (cn0 * (bar_h - 4)) / 50;
            int bx0 = pad + drawn * slot_w + 2;
            int bx1 = bx0 + slot_w - 4;
            uint32_t bc = (cn0 >= 32) ? COL_GREEN : (cn0 >= 22 ? COL_YELLOW : COL_RED);
            if (bh > 0)
                fb_rect(d, bx0, bar_y1 - bh - 1, bx1, bar_y1 - 1, bc);
            char lbl[8];
            snprintf(lbl, sizeof(lbl), "%c%d", arr[i].is_glo ? 'R' : 'G',
                     arr[i].is_glo ? (arr[i].prn - 64) : arr[i].prn);
            draw_text(d, bx0, bar_y1 + 2, lbl, 1, COL_TEXT);
        }
    }
    y = bar_y1 + 22;

    /* Rolling NMEA tail */
    int avail_lines = (H - y) / 18;
    if (avail_lines > MAX_LINES) avail_lines = MAX_LINES;
    for (int i = 0; i < avail_lines && i < st->line_count; i++) {
        int idx = (st->line_next - 1 - i + MAX_LINES) % MAX_LINES;
        draw_text(d, pad, y + i * 18, st->lines[idx], 1, COL_DIM);
    }

    display_flush(d);
}

int main(int argc, char **argv) {
    const char *log_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--log") && i + 1 < argc)
            log_path = argv[++i];
    }

    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    struct display disp;
    if (display_open(&disp) < 0) {
        fprintf(stderr, "ERROR: no DRM display found\n");
        return 1;
    }

    FILE *logf = log_path ? fopen(log_path, "a") : NULL;
    struct gnss_state st;
    memset(&st, 0, sizeof(st));
    st.hdop = 99.99; st.pdop = 99.99; st.vdop = 99.99;
    draw_screen(&disp, &st);

    char linebuf[512];
    size_t lpos = 0;
    while (!g_stop) {
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
        int r = poll(&pfd, 1, 500);
        if (r > 0 && (pfd.revents & POLLIN)) {
            char tmp[512];
            ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; i++) {
                if (tmp[i] == '\n' || lpos + 1 >= sizeof(linebuf)) {
                    linebuf[lpos] = '\0';
                    if (lpos > 0) {
                        if (logf) { fprintf(logf, "%s\n", linebuf); fflush(logf); }
                        parse_nmea(&st, linebuf);
                    }
                    lpos = 0;
                } else if (tmp[i] != '\r') {
                    linebuf[lpos++] = tmp[i];
                }
            }
        } else if (r > 0 && (pfd.revents & (POLLHUP | POLLERR))) {
            break;
        }
        if (st.dirty) {
            draw_screen(&disp, &st);
            st.dirty = 0;
        }
    }

    if (logf) fclose(logf);
    display_close(&disp);
    return 0;
}
