/*
 * Open-source MT6739 CONSYS GNSS Engine (mtk-gnss)
 *
 * Drives /dev/stpgps directly without proprietary libmnl.so or Android Bionic:
 *   - STP/DSP binary framing (AA F0 ... AA 0F, DE-stuffing, additive checksum)
 *   - DSP RX payload cipher: plain = ror3(enc ^ 0xCA)
 *   - CONSYS GPS DSP firmware upload (0xfe08 / 0xfe0c / 0xfe05)
 *   - UTC time injection (GPS week/TOW + 1 Hz DSP epoch sync)
 *   - MediaTek EPO (XTRA) parser & ICD-GPS-200 Keplerian ECEF orbit propagator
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

/* /dev/stpgps ioctls (matching mt6739-consys.c / vendor gps_drv) */
#define COMBO_IOC_GPS_IC_HW_VERSION 7
#define COMBO_IOC_GPS_IC_FW_VERSION 8

/* Physical / WGS-84 / GPS constants (ICD-GPS-200) */
#define GPS_PI         3.1415926535898
#define GPS_MU         3.986005e14       /* Earth gravitational constant (m^3/s^2) */
#define GPS_OMEGA_E    7.2921151467e-5   /* Earth rotation rate (rad/s) */
#define GPS_C          299792458.0       /* Speed of light (m/s) */
#define GPS_L1_FREQ    1575.42e6         /* GPS L1 carrier (Hz) */
#define GPS_F_REL      (-4.442807633e-10)/* Relativistic clock correction constant */
#define GPS_EPOCH_UNIX 315964800LL       /* 1980-01-06 00:00:00 UTC */
#define GPS_LEAP_SECS  18LL              /* Current GPS-UTC leap seconds */
#define SECS_PER_WEEK  604800.0

#define WGS84_A        6378137.0
#define WGS84_F        (1.0 / 298.257223563)
#define WGS84_E2       (WGS84_F * (2.0 - WGS84_F))

#define MAX_GPS_SV     32
#define MAX_GLO_SV     24
#define MAX_GAL_SV     36
#define MAX_BDS_SV     63
#define MAX_CHANNELS   48

enum {
    PVT_SYS_GPS = 0,
    PVT_SYS_GLO = 1,
    PVT_SYS_GAL = 2,
    PVT_SYS_BDS = 3,
};

static volatile sig_atomic_t g_stop = 0;

/* Broadcast Klobuchar ionospheric coefficients & leap seconds (updated by --rinex) */
static double g_iono_a[4] = { 1.118e-8, 1.490e-8, -5.960e-8, -1.192e-7 };
static double g_iono_b[4] = { 1.167e5,  1.147e5, -1.311e5,  -1.966e5  };
static bool g_iono_broadcast = false;
static int64_t g_leap_sec = GPS_LEAP_SECS;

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
 * 2. MediaTek EPO (XTRA) Orbit Parser & ICD-GPS-200 Keplerian Propagator
 * ========================================================================= */

typedef struct {
    bool valid;
    uint8_t svid;
    uint8_t fdma_svid; /* GLONASS FDMA channel + 8 (from w[16] >> 12 & 0xf) */
    uint32_t gps_hour;
    double toc, af0, af1, af2;
    double toe, sqrt_a, e, m0, i0, omega0, w;
    double delta_n, omegadot, idot;
    double crc, crs, cuc, cus, cic, cis;
} gps_ephem_t;

typedef struct {
    double x, y, z;
    double vx, vy, vz;
    double clk_bias;   /* seconds */
    double el_deg;
    double az_deg;
    double doppler_hz;
    bool valid;
} sv_pos_t;

static int32_t sign_extend(uint32_t val, int bits) {
    uint32_t m = 1U << (bits - 1);
    val &= (1U << bits) - 1;
    return (int32_t)((val ^ m) - m);
}

/*
 * Unpack one 72-byte MediaTek EPO GPS record (18 x u32 LE).
 * Words 1..14 have their upper 16 bits XOR-masked with 0x070e0000 in EPO_GR_3_1.DAT,
 * and map directly to ICD-GPS-200 Subframes 1, 2, 3.
 */
static bool epo_unpack_gps(const uint8_t rec[72], gps_ephem_t *eph) {
    uint32_t w[18];
    uint32_t xsum = 0;
    for (int i = 0; i < 18; i++) {
        w[i] = get_le32(rec + i * 4);
        if (i < 17) xsum ^= w[i];
    }
    if (xsum != w[17])
        return false;

    uint8_t svid = (uint8_t)(w[0] >> 24);
    uint32_t gps_hour = w[0] & 0x00ffffffU;
    bool is_glo = (svid >= 65 && svid <= 88);
    if (!is_glo && (svid < 1 || svid > MAX_GPS_SV))
        return false;
    /* Unhealthy / empty GLONASS slots set bit 30 of w[15] */
    if (is_glo && (w[15] & 0x40000000U))
        return false;

    /*
     * Unmask MediaTek EPO_GR_3_1.DAT obfuscation (exact libmnl.so algorithm):
     *   key  = rec[0x3c]  (w[15] byte 0, 0x1c on current MTK EPO files)
     *   k2   = ~key & 0xff
     *   mask = (key << 22) | (k2 << 1) | ((k2 ^ rec[3]) << 12)
     * Applied to words 2..13 (byte offsets 0x08..0x34 inclusive).
     */
    uint8_t key = rec[0x3c];
    if (key != 0) {
        uint32_t k2 = (uint32_t)(~key & 0xffU);
        uint32_t mask = ((uint32_t)key << 22) | (k2 << 1) | ((k2 ^ rec[3]) << 12);
        for (int i = 2; i < 14; i++)
            w[i] ^= mask;
    }

    /* Reconstruct ICD-GPS-200 24-bit subframe words (matching MNL AidEPO layout) */
    uint32_t sf1_w8  = ((w[8] >> 24) << 16) | (w[2] >> 16);
    uint32_t sf1_w9  = w[2] & 0xffffU;
    uint32_t sf1_w10 = (w[7] & 0x3fffffU) << 2;

    uint32_t sf2_w3  = ((w[8] >> 24) << 16) | (w[3] >> 16);
    uint32_t sf2_w4  = ((w[3] & 0xffffU) << 8) | (w[9] >> 24);
    uint32_t sf2_w5  = w[9] & 0xffffffU;
    uint32_t sf2_w6  = ((w[4] >> 16) << 8) | (w[10] >> 24);
    uint32_t sf2_w7  = w[10] & 0xffffffU;
    uint32_t sf2_w8  = ((w[4] & 0xffffU) << 8) | (w[11] >> 24);
    uint32_t sf2_w9  = w[11] & 0xffffffU;
    uint32_t sf2_w10 = ((w[5] >> 16) << 8);

    uint32_t sf3_w3  = ((w[5] & 0xffffU) << 8) | (w[12] >> 24);
    uint32_t sf3_w4  = w[12] & 0xffffffU;
    uint32_t sf3_w5  = ((w[6] >> 16) << 8) | (w[13] >> 24);
    uint32_t sf3_w6  = w[13] & 0xffffffU;
    uint32_t sf3_w7  = ((w[6] & 0xffffU) << 8) | (w[14] >> 24);
    uint32_t sf3_w8  = w[14] & 0xffffffU;
    uint32_t sf3_w9  = w[8] & 0xffffffU;
    uint32_t sf3_w10 = ((w[1] & 0x3fffU) << 2);

    memset(eph, 0, sizeof(*eph));
    eph->svid      = svid;
    eph->fdma_svid = is_glo ? (uint8_t)((w[16] >> 12) & 0x0fU) : 0;
    eph->gps_hour  = gps_hour;
    eph->toc      = (double)(sf1_w8 & 0xffffU) * 16.0;
    eph->af2      = (double)sign_extend((sf1_w9 >> 16) & 0xffU, 8) * ldexp(1.0, -55);
    eph->af1      = (double)sign_extend(sf1_w9 & 0xffffU, 16) * ldexp(1.0, -43);
    eph->af0      = (double)sign_extend((sf1_w10 >> 2) & 0x3fffffU, 22) * ldexp(1.0, -31);

    eph->crs      = (double)sign_extend(sf2_w3 & 0xffffU, 16) * ldexp(1.0, -5);
    eph->delta_n  = (double)sign_extend((sf2_w4 >> 8) & 0xffffU, 16) * ldexp(1.0, -43) * GPS_PI;
    uint32_t m0_u = ((sf2_w4 & 0xffU) << 24) | sf2_w5;
    eph->m0       = (double)(int32_t)m0_u * ldexp(1.0, -31) * GPS_PI;
    eph->cuc      = (double)sign_extend((sf2_w6 >> 8) & 0xffffU, 16) * ldexp(1.0, -29);
    uint32_t e_u  = ((sf2_w6 & 0xffU) << 24) | sf2_w7;
    eph->e        = (double)e_u * ldexp(1.0, -33);
    eph->cus      = (double)sign_extend((sf2_w8 >> 8) & 0xffffU, 16) * ldexp(1.0, -29);
    uint32_t sqa  = ((sf2_w8 & 0xffU) << 24) | sf2_w9;
    eph->sqrt_a   = (double)sqa * ldexp(1.0, -19);
    eph->toe      = (double)((sf2_w10 >> 8) & 0xffffU) * 16.0;

    eph->cic      = (double)sign_extend((sf3_w3 >> 8) & 0xffffU, 16) * ldexp(1.0, -29);
    uint32_t om0  = ((sf3_w3 & 0xffU) << 24) | sf3_w4;
    eph->omega0   = (double)(int32_t)om0 * ldexp(1.0, -31) * GPS_PI;
    eph->cis      = (double)sign_extend((sf3_w5 >> 8) & 0xffffU, 16) * ldexp(1.0, -29);
    uint32_t i0_u = ((sf3_w5 & 0xffU) << 24) | sf3_w6;
    eph->i0       = (double)(int32_t)i0_u * ldexp(1.0, -31) * GPS_PI;
    eph->crc      = (double)sign_extend((sf3_w7 >> 8) & 0xffffU, 16) * ldexp(1.0, -5);
    uint32_t w_u  = ((sf3_w7 & 0xffU) << 24) | sf3_w8;
    eph->w        = (double)(int32_t)w_u * ldexp(1.0, -31) * GPS_PI;
    eph->omegadot = (double)sign_extend(sf3_w9, 24) * ldexp(1.0, -43) * GPS_PI;
    eph->idot     = (double)sign_extend((sf3_w10 >> 2) & 0x3fffU, 14) * ldexp(1.0, -43) * GPS_PI;

    /* Sanity check MEO orbit (GPS sqrt_a ~ 5153.6, GLONASS sqrt_a ~ 5050.6) */
    if (eph->sqrt_a < 4900.0 || eph->sqrt_a > 5300.0 || eph->e > 0.1)
        return false;

    eph->valid = true;
    return true;
}

static int epo_load_file_gr(const char *path, uint32_t cur_gps_hour,
                            gps_ephem_t ephs[MAX_GPS_SV + 1],
                            gps_ephem_t glo_ephs[25], int *glo_count) {
    if (glo_count) *glo_count = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return -errno;

    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize < 72 || (fsize % 72) != 0) {
        fclose(f);
        return -EINVAL;
    }

    int nrec = (int)(fsize / 72);
    uint8_t rec[72];
    int best_diff = 1000000;
    uint32_t best_hour = 0;

    /* Find closest 6-hour EPO epoch to cur_gps_hour */
    for (int i = 0; i < nrec; i++) {
        if (fread(rec, 1, 72, f) != 72) break;
        uint32_t w0 = get_le32(rec);
        uint8_t svid = (uint8_t)(w0 >> 24);
        uint32_t hr = w0 & 0x00ffffffU;
        if (svid == 1) {
            int diff = (int)cur_gps_hour - (int)hr;
            if (diff < 0) diff = -diff;
            if (diff < best_diff) {
                best_diff = diff;
                best_hour = hr;
            }
        }
    }

    fseek(f, 0, SEEK_SET);
    int loaded = 0, gloaded = 0;
    for (int i = 0; i < nrec; i++) {
        if (fread(rec, 1, 72, f) != 72) break;
        uint32_t w0 = get_le32(rec);
        uint8_t svid = (uint8_t)(w0 >> 24);
        uint32_t hr = w0 & 0x00ffffffU;
        if (hr != best_hour)
            continue;
        if (svid >= 1 && svid <= MAX_GPS_SV) {
            if (epo_unpack_gps(rec, &ephs[svid]))
                loaded++;
        } else if (glo_ephs && svid >= 65 && svid <= 88) {
            int slot = (int)svid - 64;
            if (epo_unpack_gps(rec, &glo_ephs[slot]))
                gloaded++;
        }
    }
    fclose(f);
    if (glo_count) *glo_count = gloaded;
    fprintf(stderr, "[EPO] Loaded %d GPS + %d GLONASS orbits from %s (epoch gps_hr=%u, delta=%dh)\n",
            loaded, gloaded, path, best_hour, best_diff);
    return loaded;
}

/* GLONASS PZ-90 Cartesian state vector (from RINEX v3/v4 broadcast nav) */
#define PZ90_MU      3.9860044e14
#define PZ90_AE      6378136.0
#define PZ90_J20     1.0826257e-3
#define PZ90_OMEGA_E 7.292115e-5

typedef struct {
    bool valid;
    uint8_t slot;      /* 1..24 */
    uint8_t fdma_svid; /* FDMA freq_num + 8 (matching DSP 0xfe29 svid) */
    double tb_gps_sec; /* Epoch in continuous GPS seconds since 1980-01-06 */
    double clk_bias;   /* RINEX col 1 (-TauN, s) */
    double gamma_n;    /* Relative freq bias (+GammaN) */
    double x, y, z;    /* PZ-90 position (m) */
    double vx, vy, vz; /* PZ-90 velocity (m/s) */
    double ax, ay, az; /* Luni-solar acceleration (m/s^2) */
} glo_state_t;

static double rinex_parse_double(const char *s, int width) {
    char buf[32];
    int n = 0;
    for (int i = 0; i < width && s[i] && s[i] != '\r' && s[i] != '\n' && n < (int)sizeof(buf) - 1; i++) {
        char c = s[i];
        if (c == 'D' || c == 'd') c = 'E';
        buf[n++] = c;
    }
    buf[n] = '\0';
    return strtod(buf, NULL);
}

/* Howard Hinnant's civil date to Unix seconds (UTC, no TZ dependency) */
static double ymdhms_to_unix(int y, int mo, int d, int h, int mi, double sec) {
    y -= (mo <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (unsigned)(mo + (mo > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + (int64_t)doe - 719468;
    return (double)days * 86400.0 + (double)h * 3600.0 + (double)mi * 60.0 + sec;
}

static void glo_deriv(const double s[6], const double a_ls[3], double ds[6]) {
    double x = s[0], y = s[1], z = s[2];
    double vx = s[3], vy = s[4], vz = s[5];
    double r2 = x * x + y * y + z * z;
    double r = sqrt(r2);
    double r3 = r2 * r;
    double k_j2 = 1.5 * PZ90_J20 * PZ90_MU * PZ90_AE * PZ90_AE / (r2 * r3);
    double zr = 5.0 * z * z / r2;
    double w2 = PZ90_OMEGA_E * PZ90_OMEGA_E;
    double mu_r3 = PZ90_MU / r3;

    ds[0] = vx;
    ds[1] = vy;
    ds[2] = vz;
    ds[3] = -mu_r3 * x - k_j2 * x * (1.0 - zr) + w2 * x + 2.0 * PZ90_OMEGA_E * vy + a_ls[0];
    ds[4] = -mu_r3 * y - k_j2 * y * (1.0 - zr) + w2 * y - 2.0 * PZ90_OMEGA_E * vx + a_ls[1];
    ds[5] = -mu_r3 * z - k_j2 * z * (3.0 - zr) + a_ls[2];
}

static void glo_propagate_rk4(const glo_state_t *g, double t_gps_sec, sv_pos_t *out) {
    memset(out, 0, sizeof(*out));
    if (!g->valid) return;
    double dt_total = t_gps_sec - g->tb_gps_sec;
    if (fabs(dt_total) > 7200.0) return;

    double s[6] = { g->x, g->y, g->z, g->vx, g->vy, g->vz };
    double a_ls[3] = { g->ax, g->ay, g->az };
    double t = 0.0;
    const double max_h = 60.0;

    while (fabs(dt_total - t) > 1e-6) {
        double h = dt_total - t;
        if (h > max_h) h = max_h;
        if (h < -max_h) h = -max_h;

        double k1[6], k2[6], k3[6], k4[6], tmp[6];
        glo_deriv(s, a_ls, k1);
        for (int i = 0; i < 6; i++) tmp[i] = s[i] + 0.5 * h * k1[i];
        glo_deriv(tmp, a_ls, k2);
        for (int i = 0; i < 6; i++) tmp[i] = s[i] + 0.5 * h * k2[i];
        glo_deriv(tmp, a_ls, k3);
        for (int i = 0; i < 6; i++) tmp[i] = s[i] + h * k3[i];
        glo_deriv(tmp, a_ls, k4);
        for (int i = 0; i < 6; i++)
            s[i] += (h / 6.0) * (k1[i] + 2.0 * k2[i] + 2.0 * k3[i] + k4[i]);
        t += h;
    }

    out->x = s[0]; out->y = s[1]; out->z = s[2];
    out->vx = s[3]; out->vy = s[4]; out->vz = s[5];
    out->clk_bias = g->clk_bias + g->gamma_n * dt_total;
    out->valid = true;
}

static int rinex_load_file(const char *path, double cur_gps_sec,
                           gps_ephem_t ephs[MAX_GPS_SV + 1],
                           glo_state_t glo_states[25], int *glo_count,
                           gps_ephem_t gal_ephs[MAX_GAL_SV + 1], int *gal_count,
                           gps_ephem_t bds_ephs[MAX_BDS_SV + 1], int *bds_count) {
    if (glo_count) *glo_count = 0;
    if (gal_count) *gal_count = 0;
    if (bds_count) *bds_count = 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return -errno;

    char line[256];
    bool have_gpsa = false, have_gpsb = false;
    while (fgets(line, sizeof(line), f)) {
        if (strlen(line) >= 60) {
            if (strstr(line + 60, "IONOSPHERIC CORR")) {
                if (!strncmp(line, "GPSA", 4)) {
                    for (int i = 0; i < 4; i++)
                        g_iono_a[i] = rinex_parse_double(line + 5 + i * 12, 12);
                    have_gpsa = true;
                } else if (!strncmp(line, "GPSB", 4)) {
                    for (int i = 0; i < 4; i++)
                        g_iono_b[i] = rinex_parse_double(line + 5 + i * 12, 12);
                    have_gpsb = true;
                }
            } else if (strstr(line + 60, "LEAP SECONDS")) {
                int ls = atoi(line);
                if (ls >= 10 && ls <= 50)
                    g_leap_sec = ls;
            } else if (strstr(line + 60, "END OF HEADER")) {
                break;
            }
        }
    }
    g_iono_broadcast = (have_gpsa && have_gpsb);

    double best_gps_dt[MAX_GPS_SV + 1];
    double best_glo_dt[25];
    double best_gal_dt[MAX_GAL_SV + 1];
    double best_bds_dt[MAX_BDS_SV + 1];
    for (int i = 0; i <= MAX_GPS_SV; i++) best_gps_dt[i] = 1e30;
    for (int i = 0; i < 25; i++) best_glo_dt[i] = 1e30;
    for (int i = 0; i <= MAX_GAL_SV; i++) best_gal_dt[i] = 1e30;
    for (int i = 0; i <= MAX_BDS_SV; i++) best_bds_dt[i] = 1e30;

    while (fgets(line, sizeof(line), f)) {
        char sys = line[0];
        if (sys != 'G' && sys != 'R' && sys != 'E' && sys != 'C' && sys != 'J' && sys != 'S' && sys != 'I')
            continue;

        int prn = 0, y = 0, mo = 0, d = 0, h = 0, mi = 0;
        double sec = 0.0;
        if (sscanf(line + 1, "%d %d %d %d %d %d %lf", &prn, &y, &mo, &d, &h, &mi, &sec) < 7)
            continue;

        if (sys == 'G') {
            char l[7][256];
            bool ok = true;
            for (int i = 0; i < 7; i++) {
                if (!fgets(l[i], sizeof(l[i]), f)) { ok = false; break; }
            }
            if (!ok || prn < 1 || prn > MAX_GPS_SV) continue;

            double health = rinex_parse_double(l[5] + 23, 19);
            if (health != 0.0) continue;

            double rec_gps_sec = ymdhms_to_unix(y, mo, d, h, mi, sec) - (double)GPS_EPOCH_UNIX;
            double dt = fabs(cur_gps_sec - rec_gps_sec);
            if (dt >= best_gps_dt[prn]) continue;

            gps_ephem_t e;
            memset(&e, 0, sizeof(e));
            e.valid    = true;
            e.svid     = (uint8_t)prn;
            e.gps_hour = (uint32_t)(rec_gps_sec / 3600.0);
            e.af0      = rinex_parse_double(line + 23, 19);
            e.af1      = rinex_parse_double(line + 42, 19);
            e.af2      = rinex_parse_double(line + 61, 19);

            e.crs      = rinex_parse_double(l[0] + 23, 19);
            e.delta_n  = rinex_parse_double(l[0] + 42, 19);
            e.m0       = rinex_parse_double(l[0] + 61, 19);

            e.cuc      = rinex_parse_double(l[1] + 4,  19);
            e.e        = rinex_parse_double(l[1] + 23, 19);
            e.cus      = rinex_parse_double(l[1] + 42, 19);
            e.sqrt_a   = rinex_parse_double(l[1] + 61, 19);

            e.toe      = rinex_parse_double(l[2] + 4,  19);
            e.cic      = rinex_parse_double(l[2] + 23, 19);
            e.omega0   = rinex_parse_double(l[2] + 42, 19);
            e.cis      = rinex_parse_double(l[2] + 61, 19);

            e.i0       = rinex_parse_double(l[3] + 4,  19);
            e.crc      = rinex_parse_double(l[3] + 23, 19);
            e.w        = rinex_parse_double(l[3] + 42, 19);
            e.omegadot = rinex_parse_double(l[3] + 61, 19);

            e.idot     = rinex_parse_double(l[4] + 4,  19);
            e.toc      = fmod(rec_gps_sec, SECS_PER_WEEK);
            if (e.toc < 0.0) e.toc += SECS_PER_WEEK;

            if (e.sqrt_a > 4900.0 && e.sqrt_a < 5300.0 && e.e < 0.1) {
                ephs[prn] = e;
                best_gps_dt[prn] = dt;
            }
        } else if (sys == 'R') {
            char l[3][256];
            bool ok = true;
            for (int i = 0; i < 3; i++) {
                if (!fgets(l[i], sizeof(l[i]), f)) { ok = false; break; }
            }
            if (!ok || !glo_states || prn < 1 || prn > 24) continue;

            double health = rinex_parse_double(l[0] + 61, 19);
            if (health != 0.0) continue;

            /* GLONASS RINEX epoch is UTC */
            double rec_gps_sec = ymdhms_to_unix(y, mo, d, h, mi, sec)
                               - (double)GPS_EPOCH_UNIX + (double)g_leap_sec;
            double dt = fabs(cur_gps_sec - rec_gps_sec);
            if (dt >= best_glo_dt[prn]) continue;

            int freq_num = (int)lrint(rinex_parse_double(l[1] + 61, 19));
            glo_state_t g;
            memset(&g, 0, sizeof(g));
            g.valid      = true;
            g.slot       = (uint8_t)prn;
            g.fdma_svid  = (uint8_t)(freq_num + 8);
            g.tb_gps_sec = rec_gps_sec;
            g.clk_bias   = rinex_parse_double(line + 23, 19);
            g.gamma_n    = rinex_parse_double(line + 42, 19);
            g.x          = rinex_parse_double(l[0] + 4,  19) * 1000.0;
            g.vx         = rinex_parse_double(l[0] + 23, 19) * 1000.0;
            g.ax         = rinex_parse_double(l[0] + 42, 19) * 1000.0;
            g.y          = rinex_parse_double(l[1] + 4,  19) * 1000.0;
            g.vy         = rinex_parse_double(l[1] + 23, 19) * 1000.0;
            g.ay         = rinex_parse_double(l[1] + 42, 19) * 1000.0;
            g.z          = rinex_parse_double(l[2] + 4,  19) * 1000.0;
            g.vz         = rinex_parse_double(l[2] + 23, 19) * 1000.0;
            g.az         = rinex_parse_double(l[2] + 42, 19) * 1000.0;
            glo_states[prn] = g;
            best_glo_dt[prn] = dt;
        } else if (sys == 'E' || sys == 'C') {
            char l[7][256];
            bool ok = true;
            for (int i = 0; i < 7; i++) {
                if (!fgets(l[i], sizeof(l[i]), f)) { ok = false; break; }
            }
            if (!ok) continue;
            if (sys == 'E' && (!gal_ephs || prn < 1 || prn > MAX_GAL_SV)) continue;
            if (sys == 'C' && (!bds_ephs || prn < 6 || prn > MAX_BDS_SV)) continue; /* MEO/IGSO only */

            double health = rinex_parse_double(l[5] + 23, 19);
            if (sys == 'C' && health != 0.0) continue;
            /* Galileo SVs report health bits in SV health field (bits 0..8 for E1B/E5b) */
            if (sys == 'E' && ((int)lrint(health) & 0x07) != 0) continue;

            /* Galileo epoch is GST (~GPST); BeiDou epoch is BDT (GPST - 14s) */
            double sys_offset = (sys == 'C') ? 14.0 : 0.0;
            double rec_gps_sec = ymdhms_to_unix(y, mo, d, h, mi, sec)
                               - (double)GPS_EPOCH_UNIX + sys_offset;
            double dt = fabs(cur_gps_sec - rec_gps_sec);
            double *best_dt = (sys == 'E') ? &best_gal_dt[prn] : &best_bds_dt[prn];
            if (dt >= *best_dt) continue;

            gps_ephem_t e;
            memset(&e, 0, sizeof(e));
            e.valid    = true;
            e.svid     = (uint8_t)prn;
            e.gps_hour = (uint32_t)(rec_gps_sec / 3600.0);
            e.af0      = rinex_parse_double(line + 23, 19);
            e.af1      = rinex_parse_double(line + 42, 19);
            e.af2      = rinex_parse_double(line + 61, 19);

            e.crs      = rinex_parse_double(l[0] + 23, 19);
            e.delta_n  = rinex_parse_double(l[0] + 42, 19);
            e.m0       = rinex_parse_double(l[0] + 61, 19);

            e.cuc      = rinex_parse_double(l[1] + 4,  19);
            e.e        = rinex_parse_double(l[1] + 23, 19);
            e.cus      = rinex_parse_double(l[1] + 42, 19);
            e.sqrt_a   = rinex_parse_double(l[1] + 61, 19);

            e.toe      = rinex_parse_double(l[2] + 4,  19);
            e.cic      = rinex_parse_double(l[2] + 23, 19);
            e.omega0   = rinex_parse_double(l[2] + 42, 19);
            e.cis      = rinex_parse_double(l[2] + 61, 19);

            e.i0       = rinex_parse_double(l[3] + 4,  19);
            e.crc      = rinex_parse_double(l[3] + 23, 19);
            e.w        = rinex_parse_double(l[3] + 42, 19);
            e.omegadot = rinex_parse_double(l[3] + 61, 19);

            e.idot     = rinex_parse_double(l[4] + 4,  19);
            double rec_sys_sec = rec_gps_sec - sys_offset;
            e.toc      = fmod(rec_sys_sec, SECS_PER_WEEK);
            if (e.toc < 0.0) e.toc += SECS_PER_WEEK;

            if (e.sqrt_a > 4900.0 && e.sqrt_a < 6600.0 && e.e < 0.1) {
                if (sys == 'E') gal_ephs[prn] = e;
                else bds_ephs[prn] = e;
                *best_dt = dt;
            }
        } else {
            int skip = (sys == 'S') ? 3 : 7;
            char dummy[256];
            for (int i = 0; i < skip; i++) {
                if (!fgets(dummy, sizeof(dummy), f)) break;
            }
        }
    }
    fclose(f);

    int gps_cnt = 0, glo_cnt = 0, gal_cnt = 0, bds_cnt = 0;
    for (int i = 1; i <= MAX_GPS_SV; i++)
        if (ephs[i].valid) gps_cnt++;
    if (glo_states) {
        for (int i = 1; i <= 24; i++)
            if (glo_states[i].valid) glo_cnt++;
    }
    if (gal_ephs) {
        for (int i = 1; i <= MAX_GAL_SV; i++)
            if (gal_ephs[i].valid) gal_cnt++;
    }
    if (bds_ephs) {
        for (int i = 1; i <= MAX_BDS_SV; i++)
            if (bds_ephs[i].valid) bds_cnt++;
    }
    if (glo_count) *glo_count = glo_cnt;
    if (gal_count) *gal_count = gal_cnt;
    if (bds_count) *bds_count = bds_cnt;
    fprintf(stderr, "[RINEX] Loaded %d GPS + %d GLONASS + %d Galileo + %d BeiDou orbits from %s (iono=%s leap=%llds)\n",
            gps_cnt, glo_cnt, gal_cnt, bds_cnt, path,
            g_iono_broadcast ? "broadcast" : "default", (long long)g_leap_sec);
    return gps_cnt;
}

/* Propagate GPS satellite ECEF position, velocity & clock bias at GPS TOW (ICD-GPS-200) */
static void gps_propagate_sv(const gps_ephem_t *e, double tow, sv_pos_t *out) {
    memset(out, 0, sizeof(*out));
    if (!e->valid) return;

    double a = e->sqrt_a * e->sqrt_a;
    double n0 = sqrt(GPS_MU / (a * a * a));
    double tk = tow - e->toe;
    if (tk > 302400.0) tk -= 604800.0;
    if (tk < -302400.0) tk += 604800.0;

    double n = n0 + e->delta_n;
    double mk = e->m0 + n * tk;

    /* Solve Kepler's equation E - e*sin(E) = M via Newton-Raphson */
    double ek = mk;
    for (int it = 0; it < 10; it++) {
        double f = ek - e->e * sin(ek) - mk;
        double fp = 1.0 - e->e * cos(ek);
        double d = f / fp;
        ek -= d;
        if (fabs(d) < 1e-13) break;
    }

    double sin_e = sin(ek), cos_e = cos(ek);
    double one_minus_e_cos = 1.0 - e->e * cos_e;
    double sin_v = (sqrt(1.0 - e->e * e->e) * sin_e) / one_minus_e_cos;
    double cos_v = (cos_e - e->e) / one_minus_e_cos;
    double vk = atan2(sin_v, cos_v);
    double phik = vk + e->w;

    double sin2p = sin(2.0 * phik), cos2p = cos(2.0 * phik);
    double uk = phik + e->cus * sin2p + e->cuc * cos2p;
    double rk = a * one_minus_e_cos + e->crs * sin2p + e->crc * cos2p;
    double ik = e->i0 + e->idot * tk + e->cis * sin2p + e->cic * cos2p;

    double xp = rk * cos(uk);
    double yp = rk * sin(uk);
    double omk = e->omega0 + (e->omegadot - GPS_OMEGA_E) * tk - GPS_OMEGA_E * e->toe;
    double sin_om = sin(omk), cos_om = cos(omk);
    double sin_i = sin(ik), cos_i = cos(ik);

    out->x = xp * cos_om - yp * cos_i * sin_om;
    out->y = xp * sin_om + yp * cos_i * cos_om;
    out->z = yp * sin_i;

    /* Finite-difference velocity over +-0.5s for Doppler aiding */
    double dt = 0.5;
    double ek2 = ek + (n / one_minus_e_cos) * dt;
    double sin_e2 = sin(ek2), cos_e2 = cos(ek2);
    double omec2 = 1.0 - e->e * cos_e2;
    double vk2 = atan2(sqrt(1.0 - e->e * e->e) * sin_e2 / omec2, (cos_e2 - e->e) / omec2);
    double ph2 = vk2 + e->w;
    double uk2 = ph2 + e->cus * sin(2.0 * ph2) + e->cuc * cos(2.0 * ph2);
    double rk2 = a * omec2 + e->crs * sin(2.0 * ph2) + e->crc * cos(2.0 * ph2);
    double ik2 = e->i0 + e->idot * (tk + dt) + e->cis * sin(2.0 * ph2) + e->cic * cos(2.0 * ph2);
    double om2 = e->omega0 + (e->omegadot - GPS_OMEGA_E) * (tk + dt) - GPS_OMEGA_E * e->toe;
    double x2 = rk2 * cos(uk2) * cos(om2) - rk2 * sin(uk2) * cos(ik2) * sin(om2);
    double y2 = rk2 * cos(uk2) * sin(om2) + rk2 * sin(uk2) * cos(ik2) * cos(om2);
    double z2 = rk2 * sin(uk2) * sin(ik2);

    out->vx = (x2 - out->x) / dt;
    out->vy = (y2 - out->y) / dt;
    out->vz = (z2 - out->z) / dt;

    /* Satellite clock bias (polynomial + relativistic) */
    double dtc = tow - e->toc;
    if (dtc > 302400.0) dtc -= 604800.0;
    if (dtc < -302400.0) dtc += 604800.0;
    double dtr = GPS_F_REL * e->e * e->sqrt_a * sin_e;
    out->clk_bias = e->af0 + e->af1 * dtc + e->af2 * dtc * dtc + dtr;
    out->valid = true;
}

/* =========================================================================
 * 3. WGS-84 Geodetic <-> ECEF & Iterative WLS PVT Solver
 * ========================================================================= */

static void lla_to_ecef(double lat_deg, double lon_deg, double alt_m, double ecef[3]) {
    double lat = lat_deg * GPS_PI / 180.0;
    double lon = lon_deg * GPS_PI / 180.0;
    double sin_lat = sin(lat), cos_lat = cos(lat);
    double n = WGS84_A / sqrt(1.0 - WGS84_E2 * sin_lat * sin_lat);
    ecef[0] = (n + alt_m) * cos_lat * cos(lon);
    ecef[1] = (n + alt_m) * cos_lat * sin(lon);
    ecef[2] = (n * (1.0 - WGS84_E2) + alt_m) * sin_lat;
}

static void ecef_to_lla(const double ecef[3], double *lat_deg, double *lon_deg, double *alt_m) {
    double x = ecef[0], y = ecef[1], z = ecef[2];
    double p = sqrt(x * x + y * y);
    double lon = atan2(y, x);
    double lat = atan2(z, p * (1.0 - WGS84_E2));
    for (int i = 0; i < 6; i++) {
        double s = sin(lat);
        double n = WGS84_A / sqrt(1.0 - WGS84_E2 * s * s);
        lat = atan2(z + WGS84_E2 * n * s, p);
    }
    double s = sin(lat);
    double n = WGS84_A / sqrt(1.0 - WGS84_E2 * s * s);
    double alt = (fabs(cos(lat)) > 1e-6) ? (p / cos(lat) - n) : (fabs(z) / fabs(s) - n * (1.0 - WGS84_E2));
    *lat_deg = lat * 180.0 / GPS_PI;
    *lon_deg = lon * 180.0 / GPS_PI;
    *alt_m = alt;
}

static void compute_el_az_doppler(const double rx_ecef[3], double lat_deg, double lon_deg, sv_pos_t *sv) {
    if (!sv->valid) return;
    double dx = sv->x - rx_ecef[0];
    double dy = sv->y - rx_ecef[1];
    double dz = sv->z - rx_ecef[2];
    double rng = sqrt(dx * dx + dy * dy + dz * dz);
    if (rng < 1.0) return;

    double lat = lat_deg * GPS_PI / 180.0;
    double lon = lon_deg * GPS_PI / 180.0;
    double sl = sin(lat), cl = cos(lat), so = sin(lon), co = cos(lon);

    double e = -so * dx + co * dy;
    double n = -sl * co * dx - sl * so * dy + cl * dz;
    double u =  cl * co * dx + cl * so * dy + sl * dz;

    sv->el_deg = asin(u / rng) * 180.0 / GPS_PI;
    sv->az_deg = atan2(e, n) * 180.0 / GPS_PI;
    if (sv->az_deg < 0.0) sv->az_deg += 360.0;

    double range_rate = (dx * sv->vx + dy * sv->vy + dz * sv->vz) / rng;
    sv->doppler_hz = -range_rate * (GPS_L1_FREQ / GPS_C);
}

static bool solve_nxn(int n, double A[7][7], double b[7], double x[7]) {
    double M[7][8];
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) M[i][j] = A[i][j];
        M[i][n] = b[i];
    }
    for (int col = 0; col < n; col++) {
        int piv = col;
        for (int r = col + 1; r < n; r++)
            if (fabs(M[r][col]) > fabs(M[piv][col])) piv = r;
        if (fabs(M[piv][col]) < 1e-12) return false;
        if (piv != col) {
            for (int j = col; j <= n; j++) {
                double t = M[col][j]; M[col][j] = M[piv][j]; M[piv][j] = t;
            }
        }
        double inv = 1.0 / M[col][col];
        for (int j = col; j <= n; j++) M[col][j] *= inv;
        for (int r = 0; r < n; r++) {
            if (r == col) continue;
            double f = M[r][col];
            for (int j = col; j <= n; j++) M[r][j] -= f * M[col][j];
        }
    }
    for (int i = 0; i < n; i++) x[i] = M[i][n];
    return true;
}

typedef struct {
    double pr_m;
    sv_pos_t sv;
    double weight;
    uint8_t sys; /* PVT_SYS_GPS / GLO / GAL / BDS */
} pvt_obs_t;

typedef struct {
    bool valid;
    double lat, lon, alt;       /* WGS-84 ellipsoid height (m) */
    double geoid_sep;           /* geoid undulation N (m): MSL = alt - N */
    double ecef[3];
    double clk_bias_m;          /* GPS receiver clock bias (m) */
    double glo_bias_m;          /* GLONASS - GPS inter-system bias (m) */
    double gal_bias_m;          /* Galileo - GPS inter-system bias (m) */
    double bds_bias_m;          /* BeiDou  - GPS inter-system bias (m) */
    double pdop, hdop, vdop;
    int num_used;
    int num_glo;
    int num_gal;
    int num_bds;
} pvt_sol_t;

/*
 * Coarse global EGM96 geoid undulation N (meters, MSL = h_wgs84 - N)
 * using the dominant regional anomalies (no external grid file needed).
 * Typical error: ~5-12 m globally.
 */
static double geoid_sep_m(double lat_deg, double lon_deg) {
    static const struct { double lat, lon, amp, sig; } lumps[] = {
        {   5.0,   79.0, -105.0, 26.0 }, /* Indian Ocean low */
        {  65.0,  -24.0,   58.0, 18.0 }, /* North Atlantic / Iceland high */
        {  46.0,   10.0,   38.0, 18.0 }, /* Western Europe / Alps high */
        {  -5.0,  140.0,   72.0, 25.0 }, /* Western Pacific / PNG high */
        {  30.0,  145.0,   42.0, 22.0 }, /* Japan / NW Pacific high */
        { -18.0,  -70.0,   44.0, 20.0 }, /* Andes high */
        {  52.0,  -92.0,  -40.0, 26.0 }, /* Hudson Bay / North America low */
        {  28.0,  -66.0,  -42.0, 22.0 }, /* Western Atlantic low */
        { -78.0, -150.0,  -55.0, 24.0 }, /* Ross Sea / Antarctica low */
        { -30.0,   25.0,   32.0, 22.0 }, /* Southern Africa high */
        {  25.0,   55.0,  -35.0, 18.0 }, /* Persian Gulf / Arabia low */
    };
    double n = 0.0;
    double lat1 = lat_deg * GPS_PI / 180.0;
    double lon1 = lon_deg * GPS_PI / 180.0;
    for (size_t i = 0; i < sizeof(lumps) / sizeof(lumps[0]); i++) {
        double lat2 = lumps[i].lat * GPS_PI / 180.0;
        double lon2 = lumps[i].lon * GPS_PI / 180.0;
        double cd = sin(lat1) * sin(lat2) + cos(lat1) * cos(lat2) * cos(lon1 - lon2);
        if (cd > 1.0) cd = 1.0;
        if (cd < -1.0) cd = -1.0;
        double deg = acos(cd) * 180.0 / GPS_PI;
        double s = lumps[i].sig;
        n += lumps[i].amp * exp(-(deg * deg) / (2.0 * s * s));
    }
    return n;
}

/*
 * Saastamoinen tropospheric delay model (meters) using standard atmosphere
 * (P0=1013.25 hPa, T0=15 C, RH=50%). Valid for h < 11 km; clamps el >= 5 deg.
 */
static double tropo_saastamoinen(double el_rad, double alt_m) {
    if (alt_m < -500.0) alt_m = -500.0;
    if (alt_m > 11000.0) alt_m = 11000.0;
    if (el_rad < 5.0 * GPS_PI / 180.0) el_rad = 5.0 * GPS_PI / 180.0;

    double h_km = alt_m * 1e-3;
    double p = 1013.25 * pow(1.0 - 2.2557e-5 * alt_m, 5.2568);
    double t = 288.15 - 6.5e-3 * alt_m;
    double rh = 0.50;
    double e = rh * 6.108 * exp((17.15 * (t - 273.15)) / (t - 38.45));
    double z = 0.5 * GPS_PI - el_rad;
    double tz = cos(z);
    if (tz < 0.08) tz = 0.08;

    double b = 1.156 - 0.145 * h_km; /* coarse Saastamoinen B term (hPa) */
    double tan_z = tan(z);
    return 0.002277 * (p + (1255.0 / t + 0.05) * e - b * tan_z * tan_z) / tz;
}

/*
 * Klobuchar ionospheric L1 delay model (ICD-GPS-200 Section 20.3.3.5.2.5).
 * Uses default quiet mid-latitude alpha/beta coefficients when no broadcast
 * subframe 4 page 18 parameters are available.
 */
static double iono_klobuchar(double lat_deg, double lon_deg,
                             double el_rad, double az_rad, double gps_tow) {
    const double *a = g_iono_a;
    const double *b = g_iono_b;

    if (el_rad < 0.0) el_rad = 0.0;
    double el_sc = el_rad / GPS_PI;
    double lat_sc = lat_deg / 180.0;
    double lon_sc = lon_deg / 180.0;

    /* Earth-centered angle (semi-circles) */
    double psi = 0.0137 / (el_sc + 0.11) - 0.022;
    /* Sub-ionospheric latitude (semi-circles) */
    double phi_i = lat_sc + psi * cos(az_rad);
    if (phi_i > 0.416) phi_i = 0.416;
    if (phi_i < -0.416) phi_i = -0.416;
    /* Sub-ionospheric longitude (semi-circles) */
    double lam_i = lon_sc + (psi * sin(az_rad)) / cos(phi_i * GPS_PI);
    /* Geomagnetic latitude (semi-circles) */
    double phi_m = phi_i + 0.064 * cos((lam_i - 1.617) * GPS_PI);

    /* Local time (seconds) */
    double t = 43200.0 * lam_i + gps_tow;
    t = fmod(t, 86400.0);
    if (t < 0.0) t += 86400.0;

    /* Slant factor */
    double f_slant = 1.0 + 16.0 * pow(0.53 - el_sc, 3.0);

    double amp = a[0] + phi_m * (a[1] + phi_m * (a[2] + phi_m * a[3]));
    if (amp < 0.0) amp = 0.0;
    double per = b[0] + phi_m * (b[1] + phi_m * (b[2] + phi_m * b[3]));
    if (per < 72000.0) per = 72000.0;

    double x = 2.0 * GPS_PI * (t - 50400.0) / per;
    double d_iono_s;
    if (fabs(x) < 1.57)
        d_iono_s = f_slant * (5.0e-9 + amp * (1.0 - x * x * 0.5 + x * x * x * x / 24.0));
    else
        d_iono_s = f_slant * 5.0e-9;

    return d_iono_s * GPS_C;
}

static bool solve_pvt_wls(const pvt_obs_t *obs, int nobs, double gps_tow, pvt_sol_t *sol) {
    int n_gps = 0, n_glo = 0, n_gal = 0, n_bds = 0;
    for (int i = 0; i < nobs; i++) {
        if (obs[i].sys == PVT_SYS_GLO) n_glo++;
        else if (obs[i].sys == PVT_SYS_GAL) n_gal++;
        else if (obs[i].sys == PVT_SYS_BDS) n_bds++;
        else n_gps++;
    }
    int idx_glo = -1, idx_gal = -1, idx_bds = -1;
    int nstate = 4;
    if (n_glo > 0 && n_gps > 0) idx_glo = nstate++;
    if (n_gal > 0 && n_gps > 0) idx_gal = nstate++;
    if (n_bds > 0 && n_gps > 0) idx_bds = nstate++;
    if (nobs < nstate) {
        sol->valid = false;
        return false;
    }
    double x[7] = { sol->ecef[0], sol->ecef[1], sol->ecef[2], sol->clk_bias_m, 0.0, 0.0, 0.0 };
    if (idx_glo >= 0) x[idx_glo] = sol->glo_bias_m;
    if (idx_gal >= 0) x[idx_gal] = sol->gal_bias_m;
    if (idx_bds >= 0) x[idx_bds] = sol->bds_bias_m;

    for (int it = 0; it < 12; it++) {
        double HTH[7][7] = {{0}};
        double HTy[7] = {0};

        double cur_lat = 0.0, cur_lon = 0.0, cur_alt = 0.0;
        double sl = 0.0, cl = 0.0, so = 0.0, co = 0.0;
        bool use_atmo = false;
        double r_rx = sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
        if (r_rx > 6.0e6 && r_rx < 7.0e6) {
            ecef_to_lla(x, &cur_lat, &cur_lon, &cur_alt);
            if (isfinite(cur_lat) && isfinite(cur_lon) && isfinite(cur_alt)) {
                double lat_r = cur_lat * GPS_PI / 180.0;
                double lon_r = cur_lon * GPS_PI / 180.0;
                sl = sin(lat_r); cl = cos(lat_r);
                so = sin(lon_r); co = cos(lon_r);
                use_atmo = true;
            }
        }

        for (int i = 0; i < nobs; i++) {
            /* Sagnac earth-rotation correction during signal flight time */
            double dx = obs[i].sv.x - x[0];
            double dy = obs[i].sv.y - x[1];
            double dz = obs[i].sv.z - x[2];
            double r0 = sqrt(dx * dx + dy * dy + dz * dz);
            double tau = r0 / GPS_C;
            double rot = GPS_OMEGA_E * tau;
            double sx = obs[i].sv.x + rot * obs[i].sv.y;
            double sy = obs[i].sv.y - rot * obs[i].sv.x;
            double sz = obs[i].sv.z;

            dx = sx - x[0]; dy = sy - x[1]; dz = sz - x[2];
            double r = sqrt(dx * dx + dy * dy + dz * dz);
            if (r < 1e3) {
                sol->valid = false;
                return false;
            }

            double atmo_m = 0.0;
            double w = obs[i].weight;
            if (use_atmo) {
                double e_enu = -so * dx + co * dy;
                double n_enu = -sl * co * dx - sl * so * dy + cl * dz;
                double u_enu =  cl * co * dx + cl * so * dy + sl * dz;
                double su = u_enu / r;
                if (su > 1.0) su = 1.0;
                if (su < -1.0) su = -1.0;
                double el_rad = asin(su);
                double az_rad = atan2(e_enu, n_enu);
                atmo_m = tropo_saastamoinen(el_rad, cur_alt)
                       + iono_klobuchar(cur_lat, cur_lon, el_rad, az_rad, gps_tow);
                /* Elevation weighting (sin^2(el) floor) combined with C/N0 weight */
                double s_el = sin(el_rad > 0.0 ? el_rad : 0.0);
                w *= (0.05 + s_el * s_el);
                if (el_rad < 5.0 * GPS_PI / 180.0 && nobs >= nstate + 1)
                    w *= 0.1;
            }

            int isb_idx = -1;
            if (obs[i].sys == PVT_SYS_GLO) isb_idx = idx_glo;
            else if (obs[i].sys == PVT_SYS_GAL) isb_idx = idx_gal;
            else if (obs[i].sys == PVT_SYS_BDS) isb_idx = idx_bds;
            double clk_m = x[3] + ((isb_idx >= 0) ? x[isb_idx] : 0.0);
            double pred = r + clk_m - GPS_C * obs[i].sv.clk_bias + atmo_m;
            double res = obs[i].pr_m - pred;
            double h[7] = { -dx / r, -dy / r, -dz / r, 1.0, 0.0, 0.0, 0.0 };
            if (isb_idx >= 0) h[isb_idx] = 1.0;

            for (int a = 0; a < nstate; a++) {
                HTy[a] += w * h[a] * res;
                for (int b = 0; b < nstate; b++)
                    HTH[a][b] += w * h[a] * h[b];
            }
        }

        double dx_sol[7] = {0};
        if (!solve_nxn(nstate, HTH, HTy, dx_sol)) {
            sol->valid = false;
            return false;
        }

        for (int a = 0; a < nstate; a++) x[a] += dx_sol[a];
        double step = sqrt(dx_sol[0]*dx_sol[0] + dx_sol[1]*dx_sol[1] + dx_sol[2]*dx_sol[2]);
        if (step < 1e-3) break;
    }

    double rx_ecef[3] = { x[0], x[1], x[2] };
    double lat = 0.0, lon = 0.0, alt = 0.0;
    ecef_to_lla(rx_ecef, &lat, &lon, &alt);
    if (fabs(alt) >= 20000.0 || !isfinite(lat) || !isfinite(lon) || !isfinite(alt)) {
        sol->valid = false;
        return false;
    }

    /* Compute real PDOP / HDOP / VDOP in local ENU frame from (H_enu^T H_enu)^-1 */
    double lat_r = lat * GPS_PI / 180.0;
    double lon_r = lon * GPS_PI / 180.0;
    double sl = sin(lat_r), cl = cos(lat_r), so = sin(lon_r), co = cos(lon_r);
    double G[7][7] = {{0}};
    for (int i = 0; i < nobs; i++) {
        double dx = obs[i].sv.x - x[0];
        double dy = obs[i].sv.y - x[1];
        double dz = obs[i].sv.z - x[2];
        double r = sqrt(dx * dx + dy * dy + dz * dz);
        if (r < 1e3) continue;
        double e_u = (-so * dx + co * dy) / r;
        double n_u = (-sl * co * dx - sl * so * dy + cl * dz) / r;
        double u_u = ( cl * co * dx + cl * so * dy + sl * dz) / r;
        double h[7] = { -e_u, -n_u, -u_u, 1.0, 0.0, 0.0, 0.0 };
        if (obs[i].sys == PVT_SYS_GLO && idx_glo >= 0) h[idx_glo] = 1.0;
        else if (obs[i].sys == PVT_SYS_GAL && idx_gal >= 0) h[idx_gal] = 1.0;
        else if (obs[i].sys == PVT_SYS_BDS && idx_bds >= 0) h[idx_bds] = 1.0;
        for (int a = 0; a < nstate; a++)
            for (int b = 0; b < nstate; b++)
                G[a][b] += h[a] * h[b];
    }
    double Qdiag[7] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 };
    bool dop_ok = true;
    for (int k = 0; k < nstate; k++) {
        double rhs[7] = {0}, col[7] = {0};
        rhs[k] = 1.0;
        if (!solve_nxn(nstate, G, rhs, col)) {
            dop_ok = false;
            break;
        }
        Qdiag[k] = (col[k] > 0.0) ? col[k] : 0.0;
    }

    sol->ecef[0] = x[0];
    sol->ecef[1] = x[1];
    sol->ecef[2] = x[2];
    sol->clk_bias_m = x[3];
    sol->glo_bias_m = (idx_glo >= 0) ? x[idx_glo] : 0.0;
    sol->gal_bias_m = (idx_gal >= 0) ? x[idx_gal] : 0.0;
    sol->bds_bias_m = (idx_bds >= 0) ? x[idx_bds] : 0.0;
    sol->lat = lat;
    sol->lon = lon;
    sol->alt = alt;
    sol->geoid_sep = geoid_sep_m(lat, lon);
    sol->num_used = nobs;
    sol->num_glo = n_glo;
    sol->num_gal = n_gal;
    sol->num_bds = n_bds;
    if (dop_ok) {
        sol->hdop = sqrt(Qdiag[0] + Qdiag[1]);
        sol->vdop = sqrt(Qdiag[2]);
        sol->pdop = sqrt(Qdiag[0] + Qdiag[1] + Qdiag[2]);
    } else {
        sol->hdop = 99.99;
        sol->vdop = 99.99;
        sol->pdop = 99.99;
    }
    sol->valid = true;
    return true;
}

/* =========================================================================
 * 4. NMEA-0183 Output
 * ========================================================================= */

static void nmea_emit(const char *fmt, ...) {
    char body[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    uint8_t cksum = 0;
    for (const char *p = body; *p; p++)
        cksum ^= (uint8_t)*p;

    printf("$%s*%02X\r\n", body, cksum);
    fflush(stdout);
}

static void deg_to_nmea_dm(double deg, double *dm, char *hemi, char pos_c, char neg_c) {
    *hemi = (deg >= 0.0) ? pos_c : neg_c;
    double a = fabs(deg);
    int d = (int)a;
    double m = (a - d) * 60.0;
    *dm = d * 100.0 + m;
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

static int dsp_boot(int fd, dsp_rx_buf_t *rx, const char *fw_path) {
    FILE *f = fopen(fw_path, "rb");
    if (!f) {
        fprintf(stderr, "ERROR: cannot open DSP firmware '%s': %s\n", fw_path, strerror(errno));
        return -errno;
    }
    uint8_t fw[65536];
    size_t fw_len = fread(fw, 1, sizeof(fw), f);
    fclose(f);
    if (fw_len != 61440 && fw_len != 63612) {
        fprintf(stderr, "ERROR: unexpected DSP firmware size %zu (expected 61440 or 63612)\n", fw_len);
        return -EINVAL;
    }

    uint8_t boot_cfg[sizeof(DSP_BOOT_CFG)];
    memcpy(boot_cfg, DSP_BOOT_CFG, sizeof(boot_cfg));
    if (fw_len == 63612) {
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
    const gps_ephem_t glo_ephs[25], int glo_epo_count,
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
    if (glo_rnx_count > 0 || glo_epo_count > 0) {
        for (int slot = 1; slot <= 24; slot++) {
            sv_pos_t sp = { .valid = false };
            uint8_t fdma = 0;
            if (glo_rnx_count > 0) {
                if (!glo_states[slot].valid) continue;
                fdma = glo_states[slot].fdma_svid;
                glo_propagate_rk4(&glo_states[slot], gps_sec, &sp);
            } else {
                if (!glo_ephs[slot].valid) continue;
                fdma = glo_ephs[slot].fdma_svid;
                gps_propagate_sv(&glo_ephs[slot], gps_tow, &sp);
            }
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
        "  --rinex <path>    RINEX v3/v4 mixed navigation file (BRDC, GPS+GLONASS)\n"
        "  --epo <path>      MediaTek EPO_GR_3_1.DAT file for XTRA orbit injection\n"
        "  --utc <epoch>     Inject UTC Unix timestamp (default: system clock)\n"
        "  --pos <lat,lon>   Optional approximate position for visibility/Doppler aiding\n"
        "  --b58 <hex>       DSP_BOOT_CFG[58] constellation mask (default: 0x07 = G+R+E+C)\n"
        "  --duration <sec>  Run duration in seconds (default: 0 = forever)\n",
        prog);
}

int main(int argc, char **argv) {
    const char *dev_path   = "/dev/stpgps";
    const char *fw_path    = "/lib/firmware/mt6739_gps_dsp.bin";
    const char *rinex_path = NULL;
    const char *epo_path   = NULL;
    int64_t utc_inject     = 0;
    int duration_sec       = 0;
    bool have_approx_pos   = false;
    double approx_lat = 0.0, approx_lon = 0.0, approx_alt = 100.0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dev") && i + 1 < argc) dev_path = argv[++i];
        else if (!strcmp(argv[i], "--dsp-fw") && i + 1 < argc) fw_path = argv[++i];
        else if (!strcmp(argv[i], "--rinex") && i + 1 < argc) rinex_path = argv[++i];
        else if (!strcmp(argv[i], "--epo") && i + 1 < argc) epo_path = argv[++i];
        else if (!strcmp(argv[i], "--utc") && i + 1 < argc) utc_inject = strtoll(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--duration") && i + 1 < argc) duration_sec = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--b58") && i + 1 < argc) DSP_BOOT_CFG[58] = (uint8_t)strtol(argv[++i], NULL, 0);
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

    /* Load broadcast orbits (prefer RINEX v3/v4, fall back to MediaTek EPO) */
    gps_ephem_t ephs[MAX_GPS_SV + 1];
    gps_ephem_t glo_ephs[25];
    glo_state_t glo_states[25];
    gps_ephem_t gal_ephs[MAX_GAL_SV + 1];
    gps_ephem_t bds_ephs[MAX_BDS_SV + 1];
    memset(ephs, 0, sizeof(ephs));
    memset(glo_ephs, 0, sizeof(glo_ephs));
    memset(glo_states, 0, sizeof(glo_states));
    memset(gal_ephs, 0, sizeof(gal_ephs));
    memset(bds_ephs, 0, sizeof(bds_ephs));
    int epo_count = 0, glo_epo_count = 0, glo_rnx_count = 0;
    int gal_rnx_count = 0, bds_rnx_count = 0;
    uint32_t loaded_epo_hour = 0;
    double loaded_rnx_sec = 0.0;
    if (rinex_path) {
        double cur_gps_sec = (double)(utc_inject - GPS_EPOCH_UNIX + g_leap_sec);
        epo_count = rinex_load_file(rinex_path, cur_gps_sec, ephs, glo_states, &glo_rnx_count,
                                    gal_ephs, &gal_rnx_count, bds_ephs, &bds_rnx_count);
        loaded_rnx_sec = cur_gps_sec;
        /* Recompute GPS week/tow/hour in case RINEX updated leap seconds */
        unix_to_gps(utc_inject, &gps_week, &gps_tow, &gps_hour);
    } else if (epo_path) {
        epo_count = epo_load_file_gr(epo_path, gps_hour, ephs, glo_ephs, &glo_epo_count);
        loaded_epo_hour = gps_hour;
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

    /* Fill remaining GPS PRNs 1..32, GLONASS FDMA 1..14, and Galileo E01..E36 (cap at 46 for MT6765 DSP) */
    int gps_cap = have_approx_pos ? n_sched : 20;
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
    for (int ch = 1; ch <= 14 && n_sched < 38; ch++) {
        sv_sched[n_sched * 2 + 0] = (uint8_t)ch;
        sv_sched[n_sched * 2 + 1] = 0x10; /* GLONASS */
        n_sched++;
    }
    /* Open /dev/stpgps & boot CONSYS GPS DSP */
    int fd = open(dev_path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "ERROR: open(%s) failed: %s\n", dev_path, strerror(errno));
        return 1;
    }

    uint32_t hw_ver = 0, fw_ver = 0;
    ioctl(fd, COMBO_IOC_GPS_IC_HW_VERSION, &hw_ver);
    ioctl(fd, COMBO_IOC_GPS_IC_FW_VERSION, &fw_ver);
    fprintf(stderr, "[DSP] Opened %s (hw_ver=0x%x fw_ver=0x%x)\n", dev_path, hw_ver, fw_ver);

    dsp_rx_buf_t rx = { .len = 0 };
    if (dsp_boot(fd, &rx, fw_path) < 0) {
        close(fd);
        return 2;
    }

    /* Main 1 Hz GNSS measurement & navigation loop */
    uint16_t next_tick_ms = 0x03f3;
    uint8_t clk_seq = 0;
    int epochs = 0;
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
        /* Continuously refresh 0xfe03 with zenith-weighted random sampling across all 4 constellations */
        if (sol.valid && (last_sched_ep < 0 || (epochs - last_sched_ep) >= 60)) {
            uint8_t new_sched[46 * 2];
            int vg = 0, vr = 0, ve = 0, vc = 0;
            int n_new = build_weighted_schedule(
                sol.ecef, sol.lat, sol.lon, gps_week, gps_tow,
                ephs, glo_states, glo_rnx_count, glo_ephs, glo_epo_count,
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
                last_sched_ep = epochs;
                fprintf(stderr, "[SCHED] Selected %d SVs (weighted random; visible G=%d R=%d E=%d C=%d, pinned=%d)\n",
                        n_new, vg, vr, ve, vc, last_n_meas);
            }
        }
        dsp_send_epoch_cmd(fd, next_tick_ms, clk_seq++, sv_sched, n_sched, (epochs == 0));
        next_tick_ms = (uint16_t)(next_tick_ms + 1000);

        dsp_ch_meas_t meas[MAX_CHANNELS];
        int n_meas = 0;
        dsp_agc_t agc = { .valid = false };
        bool got_epoch = false;

        struct timespec t0, now;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (!g_stop) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            int elapsed = (int)((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000);
            if (elapsed >= 1500) break;

            dsp_frame_t f;
            int r = dsp_recv_frame(fd, &rx, &f, 1500 - elapsed);
            if (r <= 0) continue;

            if (f.msg_id == 0xfe28 && f.pay_len >= 6) {
                uint16_t dsp_tick = get_le16(f.pay + 3);
                next_tick_ms = (uint16_t)(dsp_tick + 1000);
                got_epoch = true;
            } else if (f.msg_id == 0xfe29 && f.pay_len >= 42 && n_meas < MAX_CHANNELS) {
                dsp_ch_meas_t *m = &meas[n_meas++];
                bool locked = (f.pay[18] == 0x05 &&
                               (f.pay[5] == 0x14 || (f.pay[2] == 0x04 && f.pay[5] == 0x10) ||
                                (f.pay[2] == 0x20 && (f.pay[5] == 0x01 || f.pay[5] == 0x10 || f.pay[5] == 0x14))));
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
        } else if (epo_path && labs((long)gps_hour - (long)loaded_epo_hour) >= 3) {
            gps_ephem_t next_ephs[MAX_GPS_SV + 1];
            gps_ephem_t next_glo[25];
            int next_gcnt = 0;
            memset(next_ephs, 0, sizeof(next_ephs));
            memset(next_glo, 0, sizeof(next_glo));
            int n = epo_load_file_gr(epo_path, gps_hour, next_ephs, next_glo, &next_gcnt);
            if (n > 0) {
                memcpy(ephs, next_ephs, sizeof(ephs));
                memcpy(glo_ephs, next_glo, sizeof(glo_ephs));
                epo_count = n;
                glo_epo_count = next_gcnt;
                loaded_epo_hour = gps_hour;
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
            if ((sol.valid || have_approx_pos) && (glo_rnx_count > 0 || glo_epo_count > 0)) {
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
                            if (glo_rnx_count > 0) {
                                if (!glo_states[slot].valid || glo_states[slot].fdma_svid != meas[i].svid)
                                    continue;
                                glo_propagate_rk4(&glo_states[slot], sv_gps_sec, &sp);
                                if (!sp.valid) continue;
                                glo_propagate_rk4(&glo_states[slot], sv_gps_sec - sp.clk_bias, &sp);
                            } else {
                                if (!glo_ephs[slot].valid || glo_ephs[slot].fdma_svid != meas[i].svid)
                                    continue;
                                gps_propagate_sv(&glo_ephs[slot], sv_tow, &sp);
                                if (!sp.valid) continue;
                                gps_propagate_sv(&glo_ephs[slot], sv_tow - sp.clk_bias, &sp);
                            }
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

        if (n_obs >= 4) {
            if (solve_pvt_wls(obs, n_obs, gps_tow, &sol)) {
                fprintf(stderr, "[FIX] lat=%.6f lon=%.6f alt=%.1f m (msl=%.1f N=%.1f) n_obs=%d (glo=%d gal=%d bds=%d) hdop=%.2f vdop=%.2f clk=%.1f m isb=%.1f m\n",
                        sol.lat, sol.lon, sol.alt, sol.alt - sol.geoid_sep, sol.geoid_sep,
                        n_obs, sol.num_glo, sol.num_gal, sol.num_bds, sol.hdop, sol.vdop,
                        sol.clk_bias_m, sol.glo_bias_m);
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
            nmea_emit("GNGGA,%02d%02d%02d.000,%09.4f,%c,%010.4f,%c,1,%02d,%.2f,%.1f,M,%.1f,M,,",
                      gmt.tm_hour, gmt.tm_min, gmt.tm_sec,
                      lat_dm, ns, lon_dm, ew, sol.num_used, sol.hdop,
                      msl_m, sol.geoid_sep);
            nmea_emit("GNRMC,%02d%02d%02d.000,A,%09.4f,%c,%010.4f,%c,0.00,0.00,%02d%02d%02d,,,A",
                      gmt.tm_hour, gmt.tm_min, gmt.tm_sec,
                      lat_dm, ns, lon_dm, ew,
                      gmt.tm_mday, gmt.tm_mon + 1, (gmt.tm_year + 1900) % 100);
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
    }

    /* Cleanly stop CONSYS GPS DSP */
    const uint8_t stop_cmd[2] = { 0x04, 0x00 };
    dsp_send_frame(fd, 0xfe05, stop_cmd, sizeof(stop_cmd));
    close(fd);
    fprintf(stderr, "[GNSS] Stopped cleanly after %d epochs.\n", epochs);
    return 0;
}
