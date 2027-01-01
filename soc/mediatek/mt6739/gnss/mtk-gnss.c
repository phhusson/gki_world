/*
 * Open-source MT6739 CONSYS GNSS Engine (mtk-gnss)
 *
 * Drives /dev/stpgps directly without proprietary libmnl.so or Android Bionic:
 *   - STP/DSP binary framing (AA F0 ... AA 0F, DE-stuffing, additive checksum)
 *   - DSP RX payload cipher: plain = ror3(enc ^ 0xCA)
 *   - CONSYS GPS DSP firmware upload (0xfe08 / 0xfe0c / 0xfe05)
 *   - UTC time injection (GPS week/TOW + 1 Hz DSP epoch sync)
 *   - RINEX v3/v4 mixed navigation parser (GPS, GLONASS PZ-90 RK4, Galileo, BeiDou)
 *   - Live DSP channel measurement & RF AGC decoder (0xfe28/0xfe29/0xfe2c/0xfe30)
 *   - Iterative Gauss-Newton WLS PVT solver (ECEF -> WGS-84)
 *   - Standard NMEA-0183 output ($GNGGA, $GPGSA, $GLGSA, $GPGSV, $GLGSV, $GNRMC, $GNVTG)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "gkiw_gnss_pvt.h"
#if defined(__has_include) && __has_include("ugnss.h")
#include "ugnss.h"
#else
#include <linux/types.h>
#define UGNSS_TYPE_NMEA		0
#define UGNSS_EV_OPEN		1
#define UGNSS_EV_CLOSE		2
#define UGNSS_EV_WRITE		3
#define UGNSS_WRITE_MAX		1024
struct ugnss_create {
	__u32 type;
	__u32 flags;
};
struct ugnss_event {
	__u32 type;
	__u32 len;
	__u8  data[UGNSS_WRITE_MAX];
};
#define UGNSS_IOCTL_MAGIC	'G'
#define UGNSS_IOCTL_CREATE	_IOW(UGNSS_IOCTL_MAGIC, 0x01, struct ugnss_create)
#define UGNSS_IOCTL_GET_ID	_IOR(UGNSS_IOCTL_MAGIC, 0x02, __u32)
#endif

/* /dev/stpgps ioctls (matching mt6739-consys.c / vendor gps_drv) */
#define COMBO_IOC_GPS_IC_HW_VERSION 7
#define COMBO_IOC_GPS_IC_FW_VERSION 8

#define MAX_CHANNELS   48

static volatile sig_atomic_t g_stop = 0;

/* Broadcast Klobuchar ionospheric coefficients & leap seconds (updated by --rinex) */
static gkiw_iono_t g_iono = {
    .a = { 1.118e-8, 1.490e-8, -5.960e-8, -1.192e-7 },
    .b = { 1.167e5,  1.147e5,  -1.311e5,  -1.966e5  },
    .broadcast = false,
    .leap_sec = GPS_LEAP_SECS,
};
#define g_leap_sec (g_iono.leap_sec)

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

/* =========================================================================
 * 1. STP / CONSYS GPS DSP Wire Framing & Cipher
 * ========================================================================= */

static inline uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int16_t get_le16s(const uint8_t *p) {
    return (int16_t)get_le16(p);
}

static inline int32_t get_le32s(const uint8_t *p) {
    return (int32_t)get_le32(p);
}

static inline void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)(v >> 8);
}

static inline uint8_t dsp_rx_decrypt_byte(uint8_t enc) {
    uint8_t v = enc ^ 0xCA;
    return (uint8_t)((v >> 3) | (v << 5));
}

static bool dsp_msg_is_encrypted(uint16_t msg_id) {
    return msg_id == 0xfe14 || msg_id == 0xfe28 || msg_id == 0xfe29 ||
           msg_id == 0xfe2c || msg_id == 0xfe30;
}

static int dsp_send_frame(int fd, uint16_t msg_id, const uint8_t *pay, size_t pay_len) {
    uint8_t raw[2048];
    uint8_t wire[4096];

    if (pay_len + 6 > sizeof(raw))
        return -EINVAL;

    uint16_t hdr_len = (uint16_t)(pay_len + 4); /* msg_id(2) + pay + cksum(2) */
    put_le16(raw + 0, hdr_len);
    put_le16(raw + 2, msg_id);
    if (pay_len && pay)
        memcpy(raw + 4, pay, pay_len);

    uint16_t sum = 0;
    for (size_t i = 0; i < pay_len + 4; i++)
        sum = (uint16_t)(sum + raw[i]);
    put_le16(raw + 4 + pay_len, sum);

    size_t w = 0;
    wire[w++] = 0xAA;
    wire[w++] = 0xF0;
    for (size_t i = 0; i < pay_len + 6; i++) {
        if (raw[i] == 0xAA) {
            wire[w++] = 0xDE;
            wire[w++] = 0xDF;
        } else if (raw[i] == 0xDE) {
            wire[w++] = 0xDE;
            wire[w++] = 0xE0;
        } else {
            wire[w++] = raw[i];
        }
    }
    wire[w++] = 0xAA;
    wire[w++] = 0x0F;

    size_t off = 0;
    while (off < w) {
        ssize_t n = write(fd, wire + off, w - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        off += (size_t)n;
    }
    return 0;
}

typedef struct {
    uint8_t buf[8192];
    size_t len;
} dsp_rx_buf_t;

typedef struct {
    uint16_t hdr_len;
    uint16_t msg_id;
    uint8_t seq;
    uint8_t pay[2048];
    size_t pay_len;
} dsp_frame_t;

/* Pop one complete framed message from rx->buf; returns 1 if popped, 0 if need more data */
static int dsp_pop_frame(dsp_rx_buf_t *rx, dsp_frame_t *out) {
    while (rx->len >= 2) {
        /* Find AA F0 start sync */
        size_t start = 0;
        while (start + 1 < rx->len && !(rx->buf[start] == 0xAA && rx->buf[start + 1] == 0xF0))
            start++;
        if (start > 0) {
            memmove(rx->buf, rx->buf + start, rx->len - start);
            rx->len -= start;
        }
        if (rx->len < 4)
            return 0;

        /* Scan for AA 0F end sync */
        size_t end = 2;
        bool found = false;
        while (end + 1 < rx->len) {
            if (rx->buf[end] == 0xAA && rx->buf[end + 1] == 0x0F) {
                found = true;
                break;
            }
            end++;
        }
        if (!found) {
            if (rx->len > 4096) {
                /* Drop corrupt leading sync */
                memmove(rx->buf, rx->buf + 2, rx->len - 2);
                rx->len -= 2;
                continue;
            }
            return 0;
        }

        /* Unstuff payload between [2 .. end) */
        uint8_t raw[2048];
        size_t rlen = 0;
        for (size_t i = 2; i < end && rlen < sizeof(raw); ) {
            if (rx->buf[i] == 0xDE && i + 1 < end) {
                if (rx->buf[i + 1] == 0xDF) { raw[rlen++] = 0xAA; i += 2; continue; }
                if (rx->buf[i + 1] == 0xE0) { raw[rlen++] = 0xDE; i += 2; continue; }
            }
            raw[rlen++] = rx->buf[i++];
        }

        /* Consume frame from rx->buf */
        size_t next = end + 2;
        memmove(rx->buf, rx->buf + next, rx->len - next);
        rx->len -= next;

        if (rlen < 6)
            continue;

        uint16_t cksum = get_le16(raw + rlen - 2);
        uint16_t sum = 0;
        for (size_t i = 0; i < rlen - 2; i++)
            sum = (uint16_t)(sum + raw[i]);
        if (sum != cksum)
            continue;

        out->hdr_len = get_le16(raw + 0);
        out->seq = (uint8_t)(out->hdr_len >> 12);
        out->msg_id = get_le16(raw + 2);
        out->pay_len = rlen - 6;
        if (out->pay_len > sizeof(out->pay))
            out->pay_len = sizeof(out->pay);
        memcpy(out->pay, raw + 4, out->pay_len);

        if (dsp_msg_is_encrypted(out->msg_id)) {
            for (size_t i = 0; i < out->pay_len; i++)
                out->pay[i] = dsp_rx_decrypt_byte(out->pay[i]);
        }
        return 1;
    }
    return 0;
}

static int dsp_recv_frame(int fd, dsp_rx_buf_t *rx, dsp_frame_t *out, int timeout_ms) {
    if (dsp_pop_frame(rx, out))
        return 1;

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int r = poll(&pfd, 1, timeout_ms);
    if (r <= 0)
        return r;

    if (rx->len < sizeof(rx->buf)) {
        ssize_t n = read(fd, rx->buf + rx->len, sizeof(rx->buf) - rx->len);
        if (n > 0)
            rx->len += (size_t)n;
        else if (n < 0 && errno != EINTR && errno != EAGAIN)
            return -errno;
    }
    return dsp_pop_frame(rx, out);
}

static int dsp_wait_msg(int fd, dsp_rx_buf_t *rx, uint16_t want_id, dsp_frame_t *out, int timeout_ms) {
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (!g_stop) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        int elapsed = (int)((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000);
        int rem = timeout_ms - elapsed;
        if (rem <= 0)
            return 0;
        int r = dsp_recv_frame(fd, rx, out, rem);
        if (r < 0) return r;
        if (r > 0 && out->msg_id == want_id)
            return 1;
    }
    return 0;
}

/* =========================================================================
 * 2-4. Shared Orbit, RINEX, PVT/Velocity Solver & NMEA-0183 Wrappers
 *      (implemented in global/tools/gnss/gkiw_gnss_pvt.c)
 * ========================================================================= */

#define glo_propagate_rk4        gkiw_glo_propagate_rk4
#define gps_propagate_sv         gkiw_gps_propagate_sv
#define lla_to_ecef              gkiw_lla_to_ecef
#define ecef_to_lla              gkiw_ecef_to_lla
#define compute_el_az_doppler    gkiw_compute_el_az_doppler
#define solve_vel_doppler        gkiw_solve_vel_doppler
#define deg_to_nmea_dm           gkiw_deg_to_nmea_dm

static inline int rinex_load_file(const char *path, double cur_gps_sec,
                                  gps_ephem_t ephs[MAX_GPS_SV + 1],
                                  glo_state_t glo_states[MAX_GLO_SV + 1], int *glo_count,
                                  gps_ephem_t gal_ephs[MAX_GAL_SV + 1], int *gal_count,
                                  gps_ephem_t bds_ephs[MAX_BDS_SV + 1], int *bds_count) {
    return gkiw_rinex_load_file(path, cur_gps_sec, &g_iono,
                                ephs, glo_states, glo_count,
                                gal_ephs, gal_count, bds_ephs, bds_count);
}

static inline bool solve_pvt_wls(const pvt_obs_t *obs, int nobs, double gps_tow, pvt_sol_t *sol) {
    return gkiw_solve_pvt_wls(obs, nobs, gps_tow, &g_iono, sol);
}

static int g_ugnss_fd = -1;

static void ugnss_drain_events(int ufd, bool always_on, bool *want_on) {
    struct ugnss_event ev;
    for (;;) {
        ssize_t n = read(ufd, &ev, sizeof(ev));
        if (n != (ssize_t)sizeof(ev))
            break;
        if (ev.type == UGNSS_EV_OPEN)
            *want_on = true;
        else if (ev.type == UGNSS_EV_CLOSE && !always_on)
            *want_on = false;
    }
}

static void nmea_emit(const char *fmt, ...) {
    char body[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    gkiw_nmea_emit_stream(stdout, "%s", body);
    if (g_ugnss_fd >= 0)
        gkiw_nmea_emit_fd(g_ugnss_fd, "%s", body);
}

/* =========================================================================
 * 5. CONSYS GPS DSP Boot & Runtime Measurement Engine
 * ========================================================================= */

/* 106-byte MT6739/MT6765 CONSYS GPS DSP boot configuration (0xfe08) */
static uint8_t DSP_BOOT_CFG[106] = {
    0x1a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78,
    0x00, 0x80, 0x04, 0x80, 0x7b, 0x00, 0x2c, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00,
    0xff, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
    0x0f, 0x00, 0x0f, 0x00, 0xff, 0x7f, 0xff, 0xff,
    0xff, 0x7f, 0xff, 0xff, 0xff, 0x7f, 0xff, 0xff,
    0xff, 0xff, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, /* byte 58: 0x03=G+R+E, 0x06=G+C, 0x07=G+R+E+C */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d,
    0x4e, 0x4f
};

typedef struct {
    uint8_t ch_id;
    uint8_t svid;
    uint8_t gnss_type; /* 0x01 = GPS, 0x10 = GLONASS */
    uint8_t track_state;
    uint8_t cn0_dbhz;
    uint32_t code_phase;
    int16_t doppler_hz;
    double t_tx;       /* Decoded satellite transmit time (mod 98304s, seconds) */
    bool t_tx_valid;
} dsp_ch_meas_t;

typedef struct {
    uint16_t agc_i1, agc_q1, agc_i2, agc_q2;
    uint8_t jammer_ind;
    uint8_t rf_gain;
    bool valid;
} dsp_agc_t;

static bool g_b58_override = false;

static int dsp_boot(int fd, dsp_rx_buf_t *rx, const char *fw_path) {
    FILE *f = fopen(fw_path, "rb");
    if (!f) {
        fprintf(stderr, "ERROR: cannot open DSP firmware '%s': %s\n", fw_path, strerror(errno));
        return -errno;
    }
    uint8_t fw[65536];
    size_t fw_len = fread(fw, 1, sizeof(fw), f);
    fclose(f);
    if (fw_len != 45056 && fw_len != 61440 && fw_len != 63612) {
        fprintf(stderr, "ERROR: unexpected DSP firmware size %zu (expected 45056, 61440, or 63612)\n", fw_len);
        return -EINVAL;
    }

    uint8_t boot_cfg[sizeof(DSP_BOOT_CFG)];
    memcpy(boot_cfg, DSP_BOOT_CFG, sizeof(boot_cfg));
    if (fw_len == 45056) {
        /* MT8163 / MT6735M (MT6582_DSP_0050_0010) header (wcnt=0x5800, key=0x007b, 33 chunks) */
        static const uint8_t mt8163_hdr[10] = {
            0x00, 0x58, 0x00, 0x80, 0x04, 0x80, 0x7b, 0x00, 0x21, 0x00,
        };
        memcpy(boot_cfg + 14, mt8163_hdr, sizeof(mt8163_hdr));
        if (!g_b58_override)
            boot_cfg[58] = 0x05; /* MT8163/MT6735M default from vendor libmnl.so */
    } else if (fw_len == 63612) {
        /* MT6765_DSP_0015_0134 header (wcnt=0x7c3e, sum=0x000c, 46 chunks) */
        static const uint8_t mt6765_hdr[10] = {
            0x3e, 0x7c, 0x00, 0x80, 0x04, 0x80, 0x0c, 0x00, 0x2e, 0x00,
        };
        memcpy(boot_cfg + 14, mt6765_hdr, sizeof(mt6765_hdr));
    }

    dsp_frame_t resp;
    usleep(50000);
    int got_boot = 0;
    for (int attempt = 0; attempt < 5 && !g_stop; attempt++) {
        if (dsp_send_frame(fd, 0xfe08, boot_cfg, sizeof(boot_cfg)) < 0)
            return -EIO;
        if (dsp_wait_msg(fd, rx, 0xfe31, &resp, 500) > 0) {
            got_boot = 1;
            break;
        }
    }
    if (!got_boot) {
        fprintf(stderr, "ERROR: timeout waiting for DSP boot ack (0xfe31)\n");
        return -ETIMEDOUT;
    }
    fprintf(stderr, "[DSP] Boot config accepted (0xfe31, rom_id=0x%04x)\n",
            resp.pay_len >= 4 ? get_le16(resp.pay + 2) : 0);

    /* Upload 61,440-byte DSP firmware in 1400-byte chunks (0xfe0c -> 0xfe32) */
    uint16_t seq = 1;
    for (size_t off = 0; off < fw_len; off += 1400, seq++) {
        size_t chunk = fw_len - off;
        if (chunk > 1400) chunk = 1400;
        uint8_t pkt[1402];
        put_le16(pkt, seq);
        memcpy(pkt + 2, fw + off, chunk);
        if (dsp_send_frame(fd, 0xfe0c, pkt, chunk + 2) < 0)
            return -EIO;
        if (dsp_wait_msg(fd, rx, 0xfe32, &resp, 2000) <= 0) {
            fprintf(stderr, "ERROR: timeout waiting for chunk %u ack (0xfe32)\n", seq);
            return -ETIMEDOUT;
        }
    }
    fprintf(stderr, "[DSP] Uploaded %zu bytes in %u chunks cleanly\n", fw_len, seq - 1);

    /* Start DSP and wait for initial 0xfe2c ready telemetry */
    const uint8_t start_cmd[] = { 0x32, 0x00, 0x00, 0x01, 0x00 };
    dsp_send_frame(fd, 0xfe05, start_cmd, sizeof(start_cmd));
    if (dsp_wait_msg(fd, rx, 0xfe2c, &resp, 2000) <= 0) {
        fprintf(stderr, "ERROR: timeout waiting for DSP ready (0xfe2c)\n");
        return -ETIMEDOUT;
    }

    /* Post-boot DSP configuration (1 Hz measurement interval, GPS+GLONASS enabled) */
    const uint8_t c_0a[] = { 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t c_32[] = { 0x32, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t c_36[] = { 0x36, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t c_2a[] = { 0x2a, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t c_34[] = { 0x34, 0x00, 0x00, 0x01, 0x00 };
    const uint8_t c_0f[] = { 0x0f, 0x00, 0x00, 0xe8, 0x03 }; /* 1000 ms interval */
    const uint8_t c_15[] = { 0x15, 0x00, 0x00, 0x02, 0x00 };
    dsp_send_frame(fd, 0xfe05, c_0a, sizeof(c_0a));
    dsp_send_frame(fd, 0xfe05, c_32, sizeof(c_32));
    dsp_send_frame(fd, 0xfe05, c_36, sizeof(c_36));
    dsp_send_frame(fd, 0xfe05, c_2a, sizeof(c_2a));
    dsp_send_frame(fd, 0xfe05, c_34, sizeof(c_34));
    dsp_send_frame(fd, 0xfe05, c_0f, sizeof(c_0f));
    dsp_send_frame(fd, 0xfe05, c_15, sizeof(c_15));

    uint8_t sv_mask[28];
    memset(sv_mask, 0xff, sizeof(sv_mask));
    dsp_send_frame(fd, 0xfe04, sv_mask, sizeof(sv_mask));

    const uint8_t c_10[] = { 0x10, 0x00, 0x10, 0x00 };
    dsp_send_frame(fd, 0xfe08, c_10, sizeof(c_10));

    /* Query DSP version (0xfe08 18 00 -> 0xfe14) */
    const uint8_t q_ver[] = { 0x18, 0x00 };
    dsp_send_frame(fd, 0xfe08, q_ver, sizeof(q_ver));
    if (dsp_wait_msg(fd, rx, 0xfe14, &resp, 1000) > 0 && resp.pay_len >= 4) {
        fprintf(stderr, "[DSP] Running firmware version: %04X_%04X\n",
                get_le16(resp.pay), get_le16(resp.pay + 2));
    }
    return 0;
}

static void dsp_send_epoch_cmd(int fd, uint16_t next_tick_ms, uint8_t clk_seq,
                               const uint8_t *sv_list, int n_sv, bool send_sched) {
    /* 0xfe00: next DSP epoch tick (ms) */
    uint8_t fe00[4] = { 0x00, 0x00, (uint8_t)(next_tick_ms & 0xff), (uint8_t)(next_tick_ms >> 8) };
    dsp_send_frame(fd, 0xfe00, fe00, sizeof(fe00));

    /* 0xfe01: receiver clock / TCXO state */
    uint8_t fe01[17] = {
        0x00, 0x00, 0x00, 0x00, 0xb4, 0x1b, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x05, 0x00, (uint8_t)(0x82 + clk_seq), 0xa6, 0x00, 0x00
    };
    dsp_send_frame(fd, 0xfe01, fe01, sizeof(fe01));

    if (send_sched) {
        /* 0xfe03: SV acquisition/tracking schedule (only on init / rescan) */
        const uint8_t fe03_clr[2] = { 0x00, 0x00 };
        dsp_send_frame(fd, 0xfe03, fe03_clr, sizeof(fe03_clr));

        uint8_t fe03[2 + 2 * 48];
        if (n_sv > 46) n_sv = 46;
        fe03[0] = 0x01;
        fe03[1] = (uint8_t)n_sv;
        memcpy(fe03 + 2, sv_list, (size_t)n_sv * 2);
        dsp_send_frame(fd, 0xfe03, fe03, (size_t)(2 + n_sv * 2));
    }

    /* 0xfe08: 1000 ms measurement window */
    const uint8_t fe08_meas[10] = { 0x06, 0x00, 0x10, 0xa8, 0xe8, 0x03, 0xff, 0xff, 0xff, 0xff };
    dsp_send_frame(fd, 0xfe08, fe08_meas, sizeof(fe08_meas));

    /* 0xfe1c + 0xfe05 29 00: commit & latch */
    dsp_send_frame(fd, 0xfe1c, NULL, 0);
    const uint8_t fe05_poll[2] = { 0x29, 0x00 };
    dsp_send_frame(fd, 0xfe05, fe05_poll, sizeof(fe05_poll));
}

/*
 * Continuous visibility-aware scheduler:
 *   1. Pin all currently locked SVs (cn0 > 0) so refreshes never drop working locks.
 *   2. Collect all theoretically visible (> 5 deg) SVs across GPS, GLONASS, Galileo, BeiDou.
 *   3. Score each candidate by elevation (closest to zenith = higher weight: 0.15 + sin^2(el)).
 *   4. Sample remaining slots up to max_sv (46) via weighted random draw without replacement,
 *      so zenith SVs are strongly favored while occluded-sky quadrants still get sampled.
 */
typedef struct {
    uint8_t svid;
    uint8_t type;
    double el_deg;
    double weight;
} sched_cand_t;

static int build_weighted_schedule(
    const double rx_ecef[3], double lat, double lon,
    uint16_t gps_week, double gps_tow,
    const gps_ephem_t ephs[MAX_GPS_SV + 1],
    const glo_state_t glo_states[25], int glo_rnx_count,
    const gps_ephem_t gal_ephs[MAX_GAL_SV + 1], int gal_rnx_count,
    const gps_ephem_t bds_ephs[MAX_BDS_SV + 1], int bds_rnx_count,
    bool include_gal_bds,
    const dsp_ch_meas_t *locked_meas, int n_locked,
    uint8_t out_sched[46 * 2], int max_sv,
    int *out_vis_gps, int *out_vis_glo, int *out_vis_gal, int *out_vis_bds)
{
    sched_cand_t cands[128];
    int nc = 0;
    int vg = 0, vr = 0, ve = 0, vc = 0;
    double gps_week_sec = (double)gps_week * SECS_PER_WEEK;
    double gps_sec = gps_week_sec + gps_tow;

    /* GPS (0x01) */
    for (int sv = 1; sv <= MAX_GPS_SV && nc < 128; sv++) {
        if (!ephs[sv].valid) continue;
        sv_pos_t sp;
        gps_propagate_sv(&ephs[sv], gps_tow, &sp);
        if (!sp.valid) continue;
        compute_el_az_doppler(rx_ecef, lat, lon, &sp);
        if (sp.el_deg > 5.0) {
            double s = sin(sp.el_deg * GPS_PI / 180.0);
            cands[nc++] = (sched_cand_t){ (uint8_t)sv, 0x01, sp.el_deg, 0.15 + s * s };
            vg++;
        }
    }

    /* GLONASS (0x10) — deduplicate FDMA channels (highest-el healthy slot per freq+8) */
    double glo_best_el[32];
    for (int f = 0; f < 32; f++) glo_best_el[f] = -90.0;
    if (glo_rnx_count > 0) {
        for (int slot = 1; slot <= 24; slot++) {
            sv_pos_t sp = { .valid = false };
            if (!glo_states[slot].valid) continue;
            uint8_t fdma = glo_states[slot].fdma_svid;
            glo_propagate_rk4(&glo_states[slot], gps_sec, &sp);
            if (!sp.valid || fdma == 0 || fdma >= 32) continue;
            compute_el_az_doppler(rx_ecef, lat, lon, &sp);
            if (sp.el_deg > glo_best_el[fdma]) glo_best_el[fdma] = sp.el_deg;
        }
        for (int f = 1; f < 32 && nc < 128; f++) {
            if (glo_best_el[f] > 5.0) {
                double s = sin(glo_best_el[f] * GPS_PI / 180.0);
                cands[nc++] = (sched_cand_t){ (uint8_t)f, 0x10, glo_best_el[f], 0.15 + s * s };
                vr++;
            }
        }
    }

    if (include_gal_bds) {
        /* Galileo (0x04) */
        for (int sv = 1; sv <= MAX_GAL_SV && gal_rnx_count > 0 && nc < 128; sv++) {
            if (!gal_ephs[sv].valid) continue;
            sv_pos_t sp;
            gps_propagate_sv(&gal_ephs[sv], gps_tow, &sp);
            if (!sp.valid) continue;
            compute_el_az_doppler(rx_ecef, lat, lon, &sp);
            if (sp.el_deg > 5.0) {
                double s = sin(sp.el_deg * GPS_PI / 180.0);
                cands[nc++] = (sched_cand_t){ (uint8_t)sv, 0x04, sp.el_deg, 0.15 + s * s };
                ve++;
            }
        }
        /* BeiDou MEO/IGSO (0x20) when enabled in DSP_BOOT_CFG[58] */
        if (bds_rnx_count > 0 && (DSP_BOOT_CFG[58] & 0x04)) {
            for (int sv = 6; sv <= MAX_BDS_SV && nc < 128; sv++) {
                if (!bds_ephs[sv].valid) continue;
                sv_pos_t sp;
                gps_propagate_sv(&bds_ephs[sv], gps_tow - 14.0, &sp);
                if (!sp.valid) continue;
                compute_el_az_doppler(rx_ecef, lat, lon, &sp);
                if (sp.el_deg > 5.0) {
                    double s = sin(sp.el_deg * GPS_PI / 180.0);
                    cands[nc++] = (sched_cand_t){ (uint8_t)sv, 0x20, sp.el_deg, 0.15 + s * s };
                    vc++;
                }
            }
        }
    }

    int n_out = 0;
    bool used[128] = { false };

    /* 1. Pin currently locked SVs so refreshes never drop working tracks */
    if (locked_meas && n_locked > 0) {
        for (int i = 0; i < n_locked && n_out < max_sv; i++) {
            if (locked_meas[i].cn0_dbhz == 0) continue;
            bool dup = false;
            for (int k = 0; k < n_out; k++) {
                if (out_sched[k * 2 + 0] == locked_meas[i].svid &&
                    out_sched[k * 2 + 1] == locked_meas[i].gnss_type) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            out_sched[n_out * 2 + 0] = locked_meas[i].svid;
            out_sched[n_out * 2 + 1] = locked_meas[i].gnss_type;
            n_out++;
            for (int c = 0; c < nc; c++) {
                if (cands[c].svid == locked_meas[i].svid && cands[c].type == locked_meas[i].gnss_type)
                    used[c] = true;
            }
        }
    }

    /* 2. Weighted random draw without replacement (favors zenith, samples occluded skies) */
    while (n_out < max_sv) {
        double total_w = 0.0;
        for (int c = 0; c < nc; c++)
            if (!used[c]) total_w += cands[c].weight;
        if (total_w <= 0.0) break;

        double r = ((double)rand() / ((double)RAND_MAX + 1.0)) * total_w;
        int pick = -1;
        double acc = 0.0;
        for (int c = 0; c < nc; c++) {
            if (used[c]) continue;
            acc += cands[c].weight;
            if (r <= acc) { pick = c; break; }
        }
        if (pick < 0) {
            for (int c = 0; c < nc; c++)
                if (!used[c]) { pick = c; break; }
        }
        used[pick] = true;
        out_sched[n_out * 2 + 0] = cands[pick].svid;
        out_sched[n_out * 2 + 1] = cands[pick].type;
        n_out++;
    }

    if (out_vis_gps) *out_vis_gps = vg;
    if (out_vis_glo) *out_vis_glo = vr;
    if (out_vis_gal) *out_vis_gal = ve;
    if (out_vis_bds) *out_vis_bds = vc;
    return n_out;
}

static void unix_to_gps(int64_t unix_sec, uint16_t *week, double *tow, uint32_t *gps_hour) {
    int64_t gps_sec = unix_sec - GPS_EPOCH_UNIX + g_leap_sec;
    if (gps_sec < 0) gps_sec = 0;
    *week = (uint16_t)(gps_sec / 604800LL);
    *tow  = (double)(gps_sec % 604800LL);
    *gps_hour = (uint32_t)(gps_sec / 3600LL);
}

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  --dev <path>      GPS char device (default: /dev/stpgps)\n"
        "  --dsp-fw <path>   61440-byte DSP firmware (default: /lib/firmware/mt6739_gps_dsp.bin)\n"
        "  --rinex <path>    RINEX v3/v4 mixed navigation file (BRDC, G+R+E+C)\n"
        "  --utc <epoch>     Inject UTC Unix timestamp (default: system clock)\n"
        "  --pos <lat,lon>   Optional approximate position for visibility/Doppler aiding\n"
        "  --b58 <hex>       DSP_BOOT_CFG[58] constellation mask (default: 0x07 = G+R+E+C)\n"
        "  --ugnss           Expose NMEA stream via /dev/ugnss -> /dev/gnssN (on-demand power)\n"
        "  --always-on       With --ugnss, keep /dev/stpgps active even when /dev/gnssN is closed\n"
        "  --duration <sec>  Run duration in seconds (default: 0 = forever)\n",
        prog);
}

static int dsp_open_and_boot(const char *dev_path, const char *fw_path, dsp_rx_buf_t *rx) {
    int fd = open(dev_path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "ERROR: open(%s) failed: %s\n", dev_path, strerror(errno));
        return -1;
    }

    uint32_t hw_ver = 0, fw_ver = 0;
    ioctl(fd, COMBO_IOC_GPS_IC_HW_VERSION, &hw_ver);
    ioctl(fd, COMBO_IOC_GPS_IC_FW_VERSION, &fw_ver);
    fprintf(stderr, "[DSP] Opened %s (hw_ver=0x%x fw_ver=0x%x)\n", dev_path, hw_ver, fw_ver);

    rx->len = 0;
    if (dsp_boot(fd, rx, fw_path) < 0) {
        close(fd);
        return -2;
    }
    return fd;
}

static void dsp_stop_and_close(int fd) {
    const uint8_t stop_cmd[2] = { 0x04, 0x00 };
    dsp_send_frame(fd, 0xfe05, stop_cmd, sizeof(stop_cmd));
    close(fd);
}

int main(int argc, char **argv) {
    const char *dev_path   = "/dev/stpgps";
    const char *fw_path    = "/lib/firmware/mt6739_gps_dsp.bin";
    const char *rinex_path = NULL;
    int64_t utc_inject     = 0;
    int duration_sec       = 0;
    bool use_ugnss         = false;
    bool always_on         = false;
    bool have_approx_pos   = false;
    double approx_lat = 0.0, approx_lon = 0.0, approx_alt = 100.0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dev") && i + 1 < argc) dev_path = argv[++i];
        else if (!strcmp(argv[i], "--dsp-fw") && i + 1 < argc) fw_path = argv[++i];
        else if (!strcmp(argv[i], "--rinex") && i + 1 < argc) rinex_path = argv[++i];
        else if (!strcmp(argv[i], "--utc") && i + 1 < argc) utc_inject = strtoll(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--duration") && i + 1 < argc) duration_sec = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ugnss")) use_ugnss = true;
        else if (!strcmp(argv[i], "--always-on")) always_on = true;
        else if (!strcmp(argv[i], "--b58") && i + 1 < argc) {
            DSP_BOOT_CFG[58] = (uint8_t)strtol(argv[++i], NULL, 0);
            g_b58_override = true;
        }
        else if (!strcmp(argv[i], "--pos") && i + 1 < argc) {
            if (sscanf(argv[++i], "%lf,%lf", &approx_lat, &approx_lon) == 2)
                have_approx_pos = true;
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    /* UTC time injection */
    if (utc_inject > 1700000000LL) {
        struct timeval tv = { .tv_sec = (time_t)utc_inject, .tv_usec = 0 };
        settimeofday(&tv, NULL);
    } else {
        utc_inject = (int64_t)time(NULL);
    }

    uint16_t gps_week = 0;
    double gps_tow = 0.0;
    uint32_t gps_hour = 0;
    unix_to_gps(utc_inject, &gps_week, &gps_tow, &gps_hour);
    fprintf(stderr, "[GNSS] Open-source MT6739 GNSS engine | UTC=%lld -> GPS week=%u tow=%.0f (hr=%u)\n",
            (long long)utc_inject, gps_week, gps_tow, gps_hour);

    /* Load broadcast orbits from RINEX v3/v4 mixed navigation file */
    gps_ephem_t ephs[MAX_GPS_SV + 1];
    glo_state_t glo_states[25];
    gps_ephem_t gal_ephs[MAX_GAL_SV + 1];
    gps_ephem_t bds_ephs[MAX_BDS_SV + 1];
    memset(ephs, 0, sizeof(ephs));
    memset(glo_states, 0, sizeof(glo_states));
    memset(gal_ephs, 0, sizeof(gal_ephs));
    memset(bds_ephs, 0, sizeof(bds_ephs));
    int epo_count = 0, glo_rnx_count = 0;
    int gal_rnx_count = 0, bds_rnx_count = 0;
    double loaded_rnx_sec = 0.0;
    if (rinex_path) {
        double cur_gps_sec = (double)(utc_inject - GPS_EPOCH_UNIX + g_leap_sec);
        epo_count = rinex_load_file(rinex_path, cur_gps_sec, ephs, glo_states, &glo_rnx_count,
                                    gal_ephs, &gal_rnx_count, bds_ephs, &bds_rnx_count);
        loaded_rnx_sec = cur_gps_sec;
        /* Recompute GPS week/tow/hour in case RINEX updated leap seconds */
        unix_to_gps(utc_inject, &gps_week, &gps_tow, &gps_hour);
    }

    /* Build SV acquisition/tracking schedule (prioritize visible SVs if --pos given) */
    uint8_t sv_sched[64 * 2];
    int n_sched = 0;
    double rx_ecef[3] = {0};
    if (have_approx_pos)
        lla_to_ecef(approx_lat, approx_lon, approx_alt, rx_ecef);

    if (epo_count > 0) {
        sv_pos_t svp[MAX_GPS_SV + 1];
        int visible = 0;
        for (int sv = 1; sv <= MAX_GPS_SV; sv++) {
            gps_propagate_sv(&ephs[sv], gps_tow, &svp[sv]);
            if (svp[sv].valid && have_approx_pos) {
                compute_el_az_doppler(rx_ecef, approx_lat, approx_lon, &svp[sv]);
                if (svp[sv].el_deg > 5.0) {
                    visible++;
                    sv_sched[n_sched * 2 + 0] = (uint8_t)sv;
                    sv_sched[n_sched * 2 + 1] = 0x01; /* GPS */
                    n_sched++;
                }
            }
        }
        if (have_approx_pos) {
            fprintf(stderr, "[POS] Prior (%.4f, %.4f): %d/%d GPS SVs above 5 deg prioritized in schedule\n",
                    approx_lat, approx_lon, visible, epo_count);
        } else {
            double r1 = sqrt(svp[1].x*svp[1].x + svp[1].y*svp[1].y + svp[1].z*svp[1].z) / 1000.0;
            fprintf(stderr, "[EPO] Propagated %d GPS orbits (e.g. PRN01 R=%.1f km, ECEF=(%.0f,%.0f,%.0f) m)\n",
                    epo_count, r1, svp[1].x, svp[1].y, svp[1].z);
        }
    }

    /* Fill remaining GPS PRNs 1..32 and GLONASS FDMA 1..14 (cap at 46 for CONSYS DSP) */
    int gps_cap = have_approx_pos ? n_sched : 32;
    for (int sv = 1; sv <= MAX_GPS_SV && n_sched < gps_cap; sv++) {
        bool already = false;
        for (int k = 0; k < n_sched; k++)
            if (sv_sched[k * 2 + 1] == 0x01 && sv_sched[k * 2 + 0] == sv) already = true;
        if (!already) {
            sv_sched[n_sched * 2 + 0] = (uint8_t)sv;
            sv_sched[n_sched * 2 + 1] = 0x01;
            n_sched++;
        }
    }
    for (int ch = 1; ch <= 14 && n_sched < 46; ch++) {
        sv_sched[n_sched * 2 + 0] = (uint8_t)ch;
        sv_sched[n_sched * 2 + 1] = 0x10; /* GLONASS */
        n_sched++;
    }
    /* Optional /dev/ugnss virtual Linux GNSS device (/dev/gnssN) */
    if (use_ugnss) {
        int ufd = open("/dev/ugnss", O_RDWR | O_NONBLOCK);
        if (ufd < 0) {
            fprintf(stderr, "ERROR: open(/dev/ugnss) failed: %s\n", strerror(errno));
            return 1;
        }
        struct ugnss_create uc = { .type = UGNSS_TYPE_NMEA, .flags = 0 };
        __u32 gid = 0;
        if (ioctl(ufd, UGNSS_IOCTL_CREATE, &uc) < 0) {
            fprintf(stderr, "ERROR: UGNSS_IOCTL_CREATE failed: %s\n", strerror(errno));
            close(ufd);
            return 1;
        }
        ioctl(ufd, UGNSS_IOCTL_GET_ID, &gid);
        g_ugnss_fd = ufd;
        fprintf(stderr, "[UGNSS] Registered /dev/gnss%u (type=NMEA, %s)\n",
                gid, always_on ? "always-on" : "on-demand");
    }

    int fd = -1;
    dsp_rx_buf_t rx = { .len = 0 };
    bool want_on = (!use_ugnss || always_on);

    /* Main 1 Hz GNSS measurement & navigation loop */
    uint16_t next_tick_ms = 0x03f3;
    uint8_t clk_seq = 0;
    int epochs = 0;
    int session_epochs = 0;
    int last_sched_ep = -1000;
    dsp_ch_meas_t last_meas[MAX_CHANNELS];
    int last_n_meas = 0;
    srand((unsigned)(utc_inject ^ (int64_t)getpid()));
    pvt_sol_t sol;
    memset(&sol, 0, sizeof(sol));
    if (have_approx_pos) {
        sol.lat = approx_lat; sol.lon = approx_lon; sol.alt = approx_alt;
        lla_to_ecef(approx_lat, approx_lon, approx_alt, sol.ecef);
    }

    while (!g_stop && (duration_sec <= 0 || epochs < duration_sec)) {
        if (g_ugnss_fd >= 0)
            ugnss_drain_events(g_ugnss_fd, always_on, &want_on);

        if (!want_on) {
            if (fd >= 0) {
                fprintf(stderr, "[UGNSS] No consumers -> powering off %s\n", dev_path);
                dsp_stop_and_close(fd);
                fd = -1;
            }
            struct pollfd upfd = { .fd = g_ugnss_fd, .events = POLLIN };
            poll(&upfd, 1, 1000);
            continue;
        }

        if (fd < 0) {
            int rc = dsp_open_and_boot(dev_path, fw_path, &rx);
            if (rc < 0) {
                if (!use_ugnss) {
                    if (g_ugnss_fd >= 0) close(g_ugnss_fd);
                    return -rc;
                }
                sleep(1);
                continue;
            }
            fd = rc;
            next_tick_ms = 0x03f3;
            clk_seq = 0;
            session_epochs = 0;
            last_sched_ep = -1000;
            last_n_meas = 0;
        }

        /* Continuously refresh 0xfe03 with zenith-weighted random sampling across all 4 constellations */
        if (sol.valid && (last_sched_ep < 0 || (session_epochs - last_sched_ep) >= 60)) {
            uint8_t new_sched[46 * 2];
            int vg = 0, vr = 0, ve = 0, vc = 0;
            int n_new = build_weighted_schedule(
                sol.ecef, sol.lat, sol.lon, gps_week, gps_tow,
                ephs, glo_states, glo_rnx_count,
                gal_ephs, gal_rnx_count, bds_ephs, bds_rnx_count,
                true, last_meas, last_n_meas, new_sched, 46,
                &vg, &vr, &ve, &vc);
            if (n_new > 0) {
                uint8_t fe03[2 + 2 * 48];
                fe03[0] = 0x01;
                fe03[1] = (uint8_t)n_new;
                memcpy(fe03 + 2, new_sched, (size_t)n_new * 2);
                dsp_send_frame(fd, 0xfe03, fe03, (size_t)(2 + n_new * 2));
                memcpy(sv_sched, new_sched, (size_t)n_new * 2);
                n_sched = n_new;
                last_sched_ep = session_epochs;
                fprintf(stderr, "[SCHED] Selected %d SVs (weighted random; visible G=%d R=%d E=%d C=%d, pinned=%d)\n",
                        n_new, vg, vr, ve, vc, last_n_meas);
            }
        }
        dsp_send_epoch_cmd(fd, next_tick_ms, clk_seq++, sv_sched, n_sched, (session_epochs == 0));
        next_tick_ms = (uint16_t)(next_tick_ms + 1000);

        dsp_ch_meas_t meas[MAX_CHANNELS];
        int n_meas = 0;
        dsp_agc_t agc = { .valid = false };
        bool got_epoch = false;

        struct timespec t0, now;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (!g_stop) {
            if (g_ugnss_fd >= 0) {
                ugnss_drain_events(g_ugnss_fd, always_on, &want_on);
                if (!want_on)
                    break;
            }
            clock_gettime(CLOCK_MONOTONIC, &now);
            int elapsed = (int)((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000);
            if (elapsed >= 1500) break;

            int slice = 1500 - elapsed;
            if (g_ugnss_fd >= 0 && slice > 200)
                slice = 200;

            dsp_frame_t f;
            int r = dsp_recv_frame(fd, &rx, &f, slice);
            if (r <= 0) continue;

            if (f.msg_id == 0xfe28 && f.pay_len >= 6) {
                uint16_t dsp_tick = get_le16(f.pay + 3);
                next_tick_ms = (uint16_t)(dsp_tick + 1000);
                got_epoch = true;
            } else if (f.msg_id == 0xfe29 && f.pay_len >= 42 && n_meas < MAX_CHANNELS) {
                dsp_ch_meas_t *m = &meas[n_meas++];
                /*
                 * Verified MT6765 lock markers:
                 *   GPS/GLONASS: p5=0x14, p18=0x05
                 *   Galileo:     p5=0x10, p18=0x05
                 * Note: BeiDou p5=0x01 is an unconfirmed acquisition pull-in
                 * state (Doppler std ~2 kHz vs 0.6 Hz on locked GPS).
                 */
                bool locked = (f.pay[18] == 0x05 &&
                               (f.pay[5] == 0x14 ||
                                ((f.pay[2] == 0x04 || f.pay[2] == 0x20) && f.pay[5] == 0x10)));
                uint16_t z_raw = get_le16(f.pay + 23);
                /*
                 * MT6765/CONNAC1 sets p21=0x06 on some locks and p21=0x00 on
                 * others even after decoding the live GPS HOW Z-count.
                 * Unsynced channels count up from 0x0001, so treat any GPS
                 * channel with z_raw >= 0x0100 as TOW-synced.
                 */
                bool bit_sync = (locked && (f.pay[21] == 0x05 || f.pay[21] == 0x06 ||
                                (f.pay[2] == 0x01 && z_raw >= 0x0100)));
                m->ch_id       = f.pay[0];
                m->svid        = f.pay[1];
                m->gnss_type   = f.pay[2];
                m->track_state = bit_sync ? 7 : (locked ? 5 : f.pay[18]);
                m->cn0_dbhz    = locked ? f.pay[3] : 0;
                m->code_phase  = get_le32(f.pay + 27);
                m->doppler_hz  = get_le16s(f.pay + 31);
                m->t_tx        = 0.0;
                m->t_tx_valid  = false;
                if (bit_sync && m->gnss_type == 0x01) {
                    /*
                     * MT6765/CONNAC1 0xfe29 GPS transmit time fields:
                     *   p23..24 (u16) = Z-count (1.5s units, mod 65536)
                     *   p25..26 (u16) = whole 65536-chip blocks within 1.5s
                     *   p27..28 (u16) = integer C/A chips
                     *   p29..30 (u16) = fractional chip (1/65536 chip)
                     */
                    double z_cnt = (double)get_le16(f.pay + 23);
                    double chips = (double)get_le16(f.pay + 25) * 65536.0
                                 + (double)get_le16(f.pay + 27)
                                 + (double)get_le16(f.pay + 29) / 65536.0;
                    m->t_tx = z_cnt * 1.5 + chips / 1.023e6;
                    m->t_tx_valid = true;
                } else if (locked && m->gnss_type == 0x10 && z_raw >= 0x0100) {
                    /*
                     * GLONASS transmit time fields (verified to 12.7 m std):
                     *   p23..24 (u16) = integer GLONASS seconds of day (UTC+3)
                     *   p25..30       = sub-second code phase in 0.511 MHz chips
                     * Convert GLONASS time -> GPS time-of-day (mod 86400):
                     *   t_gps_sod = t_glo_sod - 10800 + 18
                     */
                    double t_glo = (double)z_raw;
                    double chips = (double)get_le16(f.pay + 25) * 65536.0
                                 + (double)get_le16(f.pay + 27)
                                 + (double)get_le16(f.pay + 29) / 65536.0;
                    m->t_tx = t_glo + chips / 0.511e6;
                    m->t_tx_valid = true;
                } else if (locked && (m->gnss_type == 0x04 || m->gnss_type == 0x20) && z_raw >= 0x0100) {
                    /*
                     * Galileo (0x04) / BeiDou (0x20) transmit time fields:
                     *   p23..24 (u16) = integer seconds of day (GST or BDT)
                     *   p25..30       = sub-second code phase (1.023 MHz E1B / 2.046 MHz B1I)
                     */
                    double chip_rate = (m->gnss_type == 0x20) ? 2.046e6 : 1.023e6;
                    double chips = (double)get_le16(f.pay + 25) * 65536.0
                                 + (double)get_le16(f.pay + 27)
                                 + (double)get_le16(f.pay + 29) / 65536.0;
                    m->t_tx = (double)z_raw + chips / chip_rate;
                    m->t_tx_valid = true;
                }
                if (locked) {
                    fprintf(stderr, "[LOCK] ch=%02u sv=%02u sys=%02x cn0=%02u dB-Hz dop=%+5d Hz sync=%u p21=%02x tow=%04x\n",
                            m->ch_id, m->svid, m->gnss_type, m->cn0_dbhz,
                            m->doppler_hz, (unsigned)bit_sync,
                            (unsigned)f.pay[21], (unsigned)get_le16(f.pay + 23));
                }
            } else if (f.msg_id == 0xfe30 && f.pay_len >= 39) {
                agc.rf_gain    = f.pay[11];
                agc.jammer_ind = f.pay[10];
                agc.agc_i1     = get_le16(f.pay + 31);
                agc.agc_q1     = get_le16(f.pay + 33);
                agc.agc_i2     = get_le16(f.pay + 35);
                agc.agc_q2     = get_le16(f.pay + 37);
                agc.valid      = true;
            } else if (f.msg_id == 0xfe2c && got_epoch) {
                break; /* End of 1 Hz DSP epoch burst */
            }
        }

        if (!want_on)
            continue;

        /* Current UTC time for NMEA & orbit propagation */
        time_t now_t = time(NULL);
        struct tm gmt;
        gmtime_r(&now_t, &gmt);
        unix_to_gps((int64_t)now_t, &gps_week, &gps_tow, &gps_hour);

        /* Refresh closest broadcast orbit set as GPS time advances */
        if (rinex_path) {
            double cur_gps_sec = (double)((int64_t)now_t - GPS_EPOCH_UNIX + g_leap_sec);
            if (fabs(cur_gps_sec - loaded_rnx_sec) >= 1800.0) {
                gps_ephem_t next_ephs[MAX_GPS_SV + 1];
                glo_state_t next_glo[25];
                gps_ephem_t next_gal[MAX_GAL_SV + 1];
                gps_ephem_t next_bds[MAX_BDS_SV + 1];
                int next_gcnt = 0, next_ecnt = 0, next_ccnt = 0;
                memset(next_ephs, 0, sizeof(next_ephs));
                memset(next_glo, 0, sizeof(next_glo));
                memset(next_gal, 0, sizeof(next_gal));
                memset(next_bds, 0, sizeof(next_bds));
                int n = rinex_load_file(rinex_path, cur_gps_sec, next_ephs, next_glo, &next_gcnt,
                                        next_gal, &next_ecnt, next_bds, &next_ccnt);
                if (n > 0) {
                    memcpy(ephs, next_ephs, sizeof(ephs));
                    memcpy(glo_states, next_glo, sizeof(glo_states));
                    memcpy(gal_ephs, next_gal, sizeof(gal_ephs));
                    memcpy(bds_ephs, next_bds, sizeof(bds_ephs));
                    epo_count = n;
                    glo_rnx_count = next_gcnt;
                    gal_rnx_count = next_ecnt;
                    bds_rnx_count = next_ccnt;
                    loaded_rnx_sec = cur_gps_sec;
                }
            }
        }

        /* Collect tracked GPS + GLONASS + Galileo + BeiDou observations for WLS PVT solver */
        pvt_obs_t obs[MAX_CHANNELS];
        int n_obs = 0;
        int n_gps_trk = 0, n_glo_trk = 0, n_gal_trk = 0, n_bds_trk = 0;
        double t_tx_ref = 0.0;
        bool have_ref = false;
        const double wrap_s = 65536.0 * 1.5; /* 98304.0 s */

        for (int i = 0; i < n_meas; i++) {
            if (meas[i].gnss_type == 0x01 && meas[i].svid >= 1 && meas[i].svid <= MAX_GPS_SV) {
                if (meas[i].cn0_dbhz > 0) n_gps_trk++;
                if (meas[i].track_state >= 7 && meas[i].t_tx_valid && ephs[meas[i].svid].valid) {
                    double tt = meas[i].t_tx;
                    if (!have_ref) {
                        t_tx_ref = tt;
                        have_ref = true;
                    } else if (tt - t_tx_ref > wrap_s * 0.5) {
                        t_tx_ref = tt;
                    } else if (t_tx_ref - tt < wrap_s * 0.5 && tt > t_tx_ref) {
                        t_tx_ref = tt;
                    }
                }
            } else if (meas[i].gnss_type == 0x10 && meas[i].cn0_dbhz > 0) {
                n_glo_trk++;
            } else if (meas[i].gnss_type == 0x04 && meas[i].cn0_dbhz > 0) {
                n_gal_trk++;
            } else if (meas[i].gnss_type == 0x20 && meas[i].cn0_dbhz > 0) {
                n_bds_trk++;
            }
        }

        if (have_ref) {
            double t_rx_ref = t_tx_ref + 0.075; /* nominal ~75 ms light travel */
            for (int i = 0; i < n_meas && n_obs < MAX_CHANNELS; i++) {
                if (meas[i].gnss_type == 0x01 && meas[i].svid >= 1 && meas[i].svid <= MAX_GPS_SV &&
                    meas[i].track_state >= 7 && meas[i].t_tx_valid && ephs[meas[i].svid].valid) {
                    double tt = meas[i].t_tx;
                    double dt = t_rx_ref - tt;
                    if (dt < -wrap_s * 0.5) dt += wrap_s;
                    if (dt > wrap_s * 0.5) dt -= wrap_s;
                    if (dt < 0.0 || dt > 0.25)
                        continue;

                    double wrap_base = floor(gps_tow / wrap_s) * wrap_s;
                    double sv_tow = wrap_base + tt;
                    if (sv_tow - gps_tow > wrap_s * 0.5) sv_tow -= wrap_s;
                    if (gps_tow - sv_tow > wrap_s * 0.5) sv_tow += wrap_s;

                    sv_pos_t sp;
                    gps_propagate_sv(&ephs[meas[i].svid], sv_tow, &sp);
                    if (sp.valid) {
                        /* Refine satellite transmit time by subtracting SV clock bias */
                        gps_propagate_sv(&ephs[meas[i].svid], sv_tow - sp.clk_bias, &sp);
                    }
                    if (sp.valid) {
                        obs[n_obs].sv = sp;
                        obs[n_obs].pr_m = dt * GPS_C;
                        obs[n_obs].weight = (meas[i].cn0_dbhz >= 25) ? 1.0 :
                                            ((meas[i].cn0_dbhz >= 20) ? 0.25 : 0.05);
                        obs[n_obs].sys = PVT_SYS_GPS;
                        n_obs++;
                    }
                }
            }

            /* Add synced GLONASS observations when we have a position prior (fix or --pos) to disambiguate antipodal slots */
            if ((sol.valid || have_approx_pos) && glo_rnx_count > 0) {
                double gps_day_base = floor(gps_tow / 86400.0) * 86400.0;
                double gps_week_sec = (double)gps_week * SECS_PER_WEEK;
                double t_glo_ref = -1.0;
                for (int i = 0; i < n_meas; i++) {
                    if (meas[i].gnss_type == 0x10 && meas[i].t_tx_valid) {
                        if (t_glo_ref < 0.0 || meas[i].t_tx > t_glo_ref)
                            t_glo_ref = meas[i].t_tx;
                    }
                }
                if (t_glo_ref >= 0.0) {
                    double t_glo_rx = t_glo_ref + 0.075;
                    for (int i = 0; i < n_meas && n_obs < MAX_CHANNELS; i++) {
                        if (meas[i].gnss_type != 0x10 || !meas[i].t_tx_valid)
                            continue;
                        double dt_g = t_glo_rx - meas[i].t_tx;
                        if (dt_g < 0.0 || dt_g > 0.25)
                            continue;
                        double glo_sod_gps = meas[i].t_tx - 10800.0 + (double)g_leap_sec;
                        double sv_tow = gps_day_base + fmod(glo_sod_gps + 86400.0, 86400.0);
                        if (sv_tow - gps_tow > 43200.0) sv_tow -= 86400.0;
                        if (gps_tow - sv_tow > 43200.0) sv_tow += 86400.0;
                        double sv_gps_sec = gps_week_sec + sv_tow;

                        /* Match FDMA channel (k+8 == meas[i].svid) to the highest-elevation healthy slot */
                        int best_slot = 0;
                        double best_el = -90.0;
                        sv_pos_t best_sp;
                        memset(&best_sp, 0, sizeof(best_sp));
                        for (int slot = 1; slot <= 24; slot++) {
                            sv_pos_t sp;
                            memset(&sp, 0, sizeof(sp));
                            if (!glo_states[slot].valid || glo_states[slot].fdma_svid != meas[i].svid)
                                continue;
                            glo_propagate_rk4(&glo_states[slot], sv_gps_sec, &sp);
                            if (!sp.valid) continue;
                            glo_propagate_rk4(&glo_states[slot], sv_gps_sec - sp.clk_bias, &sp);
                            if (!sp.valid) continue;
                            compute_el_az_doppler(sol.ecef, sol.lat, sol.lon, &sp);
                            if (sp.el_deg > best_el) {
                                best_el = sp.el_deg;
                                best_slot = slot;
                                best_sp = sp;
                            }
                        }
                        if (best_slot > 0 && best_el > 0.0) {
                            obs[n_obs].sv = best_sp;
                            obs[n_obs].pr_m = dt_g * GPS_C;
                            obs[n_obs].weight = (meas[i].cn0_dbhz >= 25) ? 0.5 : 0.15;
                            obs[n_obs].sys = PVT_SYS_GLO;
                            n_obs++;
                        }
                    }
                }
            }
            /* Add synced Galileo (0x04) and BeiDou (0x20) observations */
            for (int c_idx = 0; c_idx < 2; c_idx++) {
                uint8_t want_type = (c_idx == 0) ? 0x04 : 0x20;
                uint8_t pvt_sys   = (c_idx == 0) ? PVT_SYS_GAL : PVT_SYS_BDS;
                int avail         = (c_idx == 0) ? gal_rnx_count : bds_rnx_count;
                if (avail == 0) continue;
                double sys_tow_off = (c_idx == 1) ? -14.0 : 0.0; /* BDT = GPST - 14s */
                double day_base = floor((gps_tow + sys_tow_off) / 86400.0) * 86400.0;
                double t_ref = -1.0;
                for (int i = 0; i < n_meas; i++) {
                    if (meas[i].gnss_type == want_type && meas[i].t_tx_valid) {
                        if (t_ref < 0.0 || meas[i].t_tx > t_ref)
                            t_ref = meas[i].t_tx;
                    }
                }
                if (t_ref < 0.0) continue;
                double t_rx = t_ref + 0.075;
                for (int i = 0; i < n_meas && n_obs < MAX_CHANNELS; i++) {
                    if (meas[i].gnss_type != want_type || !meas[i].t_tx_valid)
                        continue;
                    const gps_ephem_t *eph = NULL;
                    if (c_idx == 0 && meas[i].svid >= 1 && meas[i].svid <= MAX_GAL_SV)
                        eph = &gal_ephs[meas[i].svid];
                    else if (c_idx == 1 && meas[i].svid >= 6 && meas[i].svid <= MAX_BDS_SV)
                        eph = &bds_ephs[meas[i].svid];
                    if (!eph || !eph->valid) continue;

                    double dt_s = t_rx - meas[i].t_tx;
                    if (dt_s < -32768.0) dt_s += 65536.0;
                    if (dt_s > 32768.0) dt_s -= 65536.0;
                    if (dt_s < 0.0 || dt_s > 0.25) continue;

                    double sv_tow = day_base + fmod(meas[i].t_tx, 86400.0);
                    double ref_tow = gps_tow + sys_tow_off;
                    if (sv_tow - ref_tow > 43200.0) sv_tow -= 86400.0;
                    if (ref_tow - sv_tow > 43200.0) sv_tow += 86400.0;

                    sv_pos_t sp;
                    gps_propagate_sv(eph, sv_tow, &sp);
                    if (sp.valid)
                        gps_propagate_sv(eph, sv_tow - sp.clk_bias, &sp);
                    if (sp.valid) {
                        obs[n_obs].sv = sp;
                        obs[n_obs].pr_m = dt_s * GPS_C;
                        obs[n_obs].weight = (meas[i].cn0_dbhz >= 25) ? 0.8 : 0.2;
                        obs[n_obs].sys = pvt_sys;
                        n_obs++;
                    }
                }
            }
        }

        vel_sol_t vel;
        memset(&vel, 0, sizeof(vel));
        if (n_obs >= 4) {
            if (solve_pvt_wls(obs, n_obs, gps_tow, &sol)) {
                fprintf(stderr, "[FIX] lat=%.6f lon=%.6f alt=%.1f m (msl=%.1f N=%.1f) n_obs=%d (glo=%d gal=%d bds=%d) hdop=%.2f vdop=%.2f clk=%.1f m isb=%.1f m\n",
                        sol.lat, sol.lon, sol.alt, sol.alt - sol.geoid_sep, sol.geoid_sep,
                        n_obs, sol.num_glo, sol.num_gal, sol.num_bds, sol.hdop, sol.vdop,
                        sol.clk_bias_m, sol.glo_bias_m);

                /* Solve 3D velocity & TCXO drift from live GPS/Galileo Doppler */
                dop_obs_t d_obs[MAX_CHANNELS];
                int n_dop = 0;
                for (int i = 0; i < n_meas && n_dop < MAX_CHANNELS; i++) {
                    if (meas[i].cn0_dbhz < 20) continue;
                    if (meas[i].gnss_type == 0x01 && meas[i].svid >= 1 && meas[i].svid <= MAX_GPS_SV &&
                        ephs[meas[i].svid].valid) {
                        double sv_tow = gps_tow;
                        if (meas[i].t_tx_valid) {
                            double wrap_base = floor(gps_tow / wrap_s) * wrap_s;
                            sv_tow = wrap_base + meas[i].t_tx;
                            if (sv_tow - gps_tow > wrap_s * 0.5) sv_tow -= wrap_s;
                            if (gps_tow - sv_tow > wrap_s * 0.5) sv_tow += wrap_s;
                        }
                        sv_pos_t sp;
                        gps_propagate_sv(&ephs[meas[i].svid], sv_tow, &sp);
                        if (sp.valid) {
                            d_obs[n_dop].sv = sp;
                            d_obs[n_dop].dop_hz = (double)meas[i].doppler_hz;
                            d_obs[n_dop].freq_hz = GPS_L1_FREQ;
                            d_obs[n_dop].weight = (meas[i].cn0_dbhz >= 28) ? 1.0 : 0.25;
                            n_dop++;
                        }
                    } else if (meas[i].gnss_type == 0x04 && meas[i].svid >= 1 && meas[i].svid <= MAX_GAL_SV &&
                               gal_ephs[meas[i].svid].valid) {
                        double sv_tow = gps_tow;
                        if (meas[i].t_tx_valid) {
                            double day_base = floor(gps_tow / 86400.0) * 86400.0;
                            sv_tow = day_base + fmod(meas[i].t_tx, 86400.0);
                            if (sv_tow - gps_tow > 43200.0) sv_tow -= 86400.0;
                            if (gps_tow - sv_tow > 43200.0) sv_tow += 86400.0;
                        }
                        sv_pos_t sp;
                        gps_propagate_sv(&gal_ephs[meas[i].svid], sv_tow, &sp);
                        if (sp.valid) {
                            d_obs[n_dop].sv = sp;
                            d_obs[n_dop].dop_hz = (double)meas[i].doppler_hz;
                            d_obs[n_dop].freq_hz = GPS_L1_FREQ;
                            d_obs[n_dop].weight = (meas[i].cn0_dbhz >= 28) ? 0.8 : 0.2;
                            n_dop++;
                        }
                    }
                }
                if (solve_vel_doppler(d_obs, n_dop, &sol, &vel)) {
                    fprintf(stderr, "[VEL] spd=%.2f m/s (%.2f km/h) cog=%.1f deg vu=%+.2f m/s tcxo=%+.1f Hz rms=%.2f Hz (n=%d)\n",
                            vel.speed_mps, vel.speed_mps * 3.6, vel.cog_deg, vel.vu,
                            vel.tcxo_hz, vel.rms_hz, vel.num_used);
                }
            }
        }

        /* Emit standard 1 Hz NMEA-0183 sentences */
        double lat_dm = 0.0, lon_dm = 0.0;
        char ns = 'N', ew = 'E';
        if (sol.valid) {
            deg_to_nmea_dm(sol.lat, &lat_dm, &ns, 'N', 'S');
            deg_to_nmea_dm(sol.lon, &lon_dm, &ew, 'E', 'W');
        }

        if (sol.valid) {
            double msl_m = sol.alt - sol.geoid_sep;
            double spd_kn = vel.valid ? vel.speed_mps * 1.94384449 : 0.0;
            double spd_kmh = vel.valid ? vel.speed_mps * 3.6 : 0.0;
            double cog = vel.valid ? vel.cog_deg : 0.0;
            nmea_emit("GNGGA,%02d%02d%02d.000,%09.4f,%c,%010.4f,%c,1,%02d,%.2f,%.1f,M,%.1f,M,,",
                      gmt.tm_hour, gmt.tm_min, gmt.tm_sec,
                      lat_dm, ns, lon_dm, ew, sol.num_used, sol.hdop,
                      msl_m, sol.geoid_sep);
            nmea_emit("GNRMC,%02d%02d%02d.000,A,%09.4f,%c,%010.4f,%c,%.2f,%.2f,%02d%02d%02d,,,A",
                      gmt.tm_hour, gmt.tm_min, gmt.tm_sec,
                      lat_dm, ns, lon_dm, ew, spd_kn, cog,
                      gmt.tm_mday, gmt.tm_mon + 1, (gmt.tm_year + 1900) % 100);
            nmea_emit("GNVTG,%.2f,T,,M,%.2f,N,%.2f,K,A", cog, spd_kn, spd_kmh);
        } else {
            nmea_emit("GNGGA,%02d%02d%02d.000,,,,,0,00,99.99,,M,,M,,",
                      gmt.tm_hour, gmt.tm_min, gmt.tm_sec);
            nmea_emit("GNRMC,%02d%02d%02d.000,V,,,,,0.00,0.00,%02d%02d%02d,,,N",
                      gmt.tm_hour, gmt.tm_min, gmt.tm_sec,
                      gmt.tm_mday, gmt.tm_mon + 1, (gmt.tm_year + 1900) % 100);
        }

        nmea_emit("GPGSA,A,%d,,,,,,,,,,,,,%.2f,%.2f,%.2f",
                  sol.valid ? 3 : 1,
                  sol.valid ? sol.pdop : 99.99,
                  sol.valid ? sol.hdop : 99.99,
                  sol.valid ? sol.vdop : 99.99);

        /* Emit standard $GPGSV, $GLGSV, $GAGSV, $GBGSV sentences with PRN, el, az, C/N0 */
        for (int sys = 0; sys < 4; sys++) {
            static const uint8_t types[4] = { 0x01, 0x10, 0x04, 0x20 };
            static const char *talkers[4] = { "GPGSV", "GLGSV", "GAGSV", "GBGSV" };
            uint8_t want_type = types[sys];
            const char *talker = talkers[sys];
            int prns[MAX_CHANNELS], els[MAX_CHANNELS], azs[MAX_CHANNELS], cn0s[MAX_CHANNELS];
            int cnt = 0;
            for (int i = 0; i < n_meas; i++) {
                if (meas[i].gnss_type != want_type || meas[i].cn0_dbhz == 0)
                    continue;
                int prn = meas[i].svid + (sys == 1 ? 64 : 0);
                int el = 0, az = 0;
                if (have_approx_pos) {
                    sv_pos_t sp = { .valid = false };
                    if (sys == 0 && meas[i].svid >= 1 && meas[i].svid <= MAX_GPS_SV && ephs[meas[i].svid].valid)
                        gps_propagate_sv(&ephs[meas[i].svid], gps_tow, &sp);
                    else if (sys == 2 && meas[i].svid >= 1 && meas[i].svid <= MAX_GAL_SV && gal_ephs[meas[i].svid].valid)
                        gps_propagate_sv(&gal_ephs[meas[i].svid], gps_tow, &sp);
                    else if (sys == 3 && meas[i].svid >= 6 && meas[i].svid <= MAX_BDS_SV && bds_ephs[meas[i].svid].valid)
                        gps_propagate_sv(&bds_ephs[meas[i].svid], gps_tow - 14.0, &sp);
                    if (sp.valid) {
                        compute_el_az_doppler(rx_ecef, approx_lat, approx_lon, &sp);
                        el = (int)(sp.el_deg > 0 ? sp.el_deg : 0);
                        az = (int)sp.az_deg;
                    }
                }
                prns[cnt] = prn; els[cnt] = el; azs[cnt] = az; cn0s[cnt] = meas[i].cn0_dbhz;
                cnt++;
            }
            if (cnt == 0) {
                if (sys < 2)
                    nmea_emit("%s,1,1,00", talker);
            } else {
                int nmsg = (cnt + 3) / 4;
                for (int m = 0; m < nmsg; m++) {
                    char line[160];
                    int off = snprintf(line, sizeof(line), "%s,%d,%d,%02d", talker, nmsg, m + 1, cnt);
                    for (int k = 0; k < 4 && (m * 4 + k) < cnt; k++) {
                        int idx = m * 4 + k;
                        off += snprintf(line + off, sizeof(line) - (size_t)off,
                                        ",%02d,%02d,%03d,%02d",
                                        prns[idx], els[idx], azs[idx], cn0s[idx]);
                    }
                    nmea_emit("%s", line);
                }
            }
        }

        if (agc.valid) {
            nmea_emit("PMTKAGC,%02d%02d%02d.000,%u,%u,%u,%u,%u,%u,0",
                      gmt.tm_hour, gmt.tm_min, gmt.tm_sec,
                      agc.agc_i1, agc.agc_q1, agc.agc_i2, agc.agc_q2,
                      agc.jammer_ind, agc.rf_gain);
        }

        memcpy(last_meas, meas, (size_t)n_meas * sizeof(dsp_ch_meas_t));
        last_n_meas = n_meas;

        fprintf(stderr, "[EPOCH %2d] dsp_ch=%d gps_trk=%d glo_trk=%d gal_trk=%d bds_trk=%d epo_sv=%d agc=(%u,%u,%u,%u) fix=%d\n",
                epochs + 1, n_meas, n_gps_trk, n_glo_trk, n_gal_trk, n_bds_trk, epo_count,
                agc.agc_i1, agc.agc_q1, agc.agc_i2, agc.agc_q2, sol.valid ? 1 : 0);
        epochs++;
        session_epochs++;
    }

    /* Cleanly stop CONSYS GPS DSP */
    if (fd >= 0)
        dsp_stop_and_close(fd);
    if (g_ugnss_fd >= 0) {
        close(g_ugnss_fd);
        g_ugnss_fd = -1;
    }
    fprintf(stderr, "[GNSS] Stopped cleanly after %d epochs.\n", epochs);
    return 0;
}
