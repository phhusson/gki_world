// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * cg2900-gnss - ST-Ericsson CG2900 GNSS userspace solver & /dev/ugnss daemon.
 *
 * Exposes a standard Linux GNSS receiver node (/dev/gnssN, type=NMEA) via
 * /dev/ugnss and drives /dev/cg2900_gnss (H:4 channel 0x09 from btcg2900.ko):
 *   - Powers CG2900 GNSS up on UGNSS_EV_OPEN (or immediately with --always-on)
 *     and shuts it down on UGNSS_EV_CLOSE.
 *   - Uploads the ROM 748 (G6_20_C1) patch and sends verified hex #COMD init.
 *   - Decodes live GloNav STE-U 6-bit frames ({R}, {T}, {H}, {M} RMCH,
 *     {F} SFCH subframes 1-5) including full ICD-GPS-200 ephemeris assembly
 *     and optional SF4 page 18 Klobuchar ionospheric coefficients.
 *   - Optionally preloads a RINEX v3/v4 nav file for fast cold starts.
 *   - Runs the shared Gauss-Newton WLS PVT + Doppler velocity solver
 *     (global/tools/gnss/gkiw_gnss_pvt.c) and emits standard NMEA-0183
 *     ($GNGGA, $GNRMC, $GNVTG, $GPGSA, $GPGSV) to /dev/ugnss (and/or stdout).
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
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
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "gkiw_gnss_pvt.h"
#include "ugnss.h"

#define BTPROTO_HCI 1
#define HCIDEVUP    _IOW('H', 201, int)

#define DEFAULT_COMD \
	"COMD 4 1 4;COMD 5 0;COMD 8 60;COMD 11 0;COMD 30 0 0;COMD 41 1 13;COMD 43 0 0 0"
#define DEFAULT_PATCH_1 "/lib/firmware/cg2900_rom748.patch"
#define DEFAULT_PATCH_2 "/tmp/rom748_cg2900.patch"

/* Verified from 39 live RMCH epochs + 5 SFCH subframes on BX9030V0CX:
 *   - dopp  = signed 24-bit BE in raw[8..10], units of 0.01 Hz
 *   - cms   = u16 BE in raw[22..23], milliseconds modulo 1500 ms
 *   - chips = u16 BE in raw[24..25], C/A code chips (0..1022)
 *   - cfrac = u16 BE in raw[26..27], fractional chip (0..9999 = 1/10000 chip)
 */
#define CG2900_CMS_MOD_MS   1500.0
#define CG2900_CMS_MOD_S    1.5
#define CG2900_CA_CHIP_RATE 1023000.0
#define CG2900_CFRAC_SCALE  10000.0
#define CG2900_DOPP_SCALE   100.0

#define MAX_EPOCH_SV 32

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* =========================================================================
 * ICD-GPS-200 Subframe 1-3 & SF4/P18 Decoder (from CG2900 {F} SFCH)
 * ========================================================================= */

typedef struct {
	bool have_sf1, have_sf2, have_sf3;
	uint16_t iodc;
	uint8_t iode2, iode3;
	uint8_t health;
	uint16_t week10;
	double toc, af0, af1, af2, tgd;
	double crs, delta_n, m0, cuc, e, cus, sqrt_a, toe;
	double cic, omega0, cis, i0, crc, w, omegadot, idot;

	bool have_tow;
	uint32_t last_how_tow; /* seconds of week at END of last decoded subframe */
	uint32_t last_sf_ttick;
	uint16_t last_sf_cms;
	int last_eph_iode;     /* -1 until logged */
} sf_accum_t;

static int32_t sign_ext(uint32_t v, int bits)
{
	uint32_t m = 1u << (bits - 1);

	return (int32_t)((v ^ m) - m);
}

static uint32_t gps_unwrap_week(uint16_t week10, int64_t leap_sec)
{
	time_t now = time(NULL);
	uint32_t est_week = 2400; /* safe modern baseline (>= 2026) */

	if (now > GPS_EPOCH_UNIX + 1000000000LL)
		est_week = (uint32_t)(((int64_t)now - GPS_EPOCH_UNIX + leap_sec) / 604800LL);
	uint32_t base = est_week & ~0x3ffu;
	uint32_t cand = base | (week10 & 0x3ffu);
	if ((int32_t)(cand - est_week) < -512)
		cand += 1024u;
	else if ((int32_t)(cand - est_week) > 512)
		cand -= 1024u;
	return cand;
}

static double pow2d(int exp)
{
	return ldexp(1.0, exp);
}

/* Parse 30-byte parity-stripped GPS LNAV subframe (10 x 24-bit big-endian words). */
static int gps_decode_sf_words(const uint8_t data30[30], uint8_t prn,
			       sf_accum_t *acc, gps_ephem_t *eph,
			       gkiw_iono_t *iono, uint32_t *out_how_tow,
			       uint32_t *out_sfid, uint32_t *out_week,
			       bool debug)
{
	uint32_t w[10];

	for (int i = 0; i < 10; i++) {
		w[i] = ((uint32_t)data30[3 * i] << 16) |
		       ((uint32_t)data30[3 * i + 1] << 8) |
		       (uint32_t)data30[3 * i + 2];
	}

	uint8_t tlm = (uint8_t)(w[0] >> 16);
	if (tlm != 0x8b)
		return -1;

	uint32_t tow_count = (w[1] >> 7) & 0x1ffffu;
	uint32_t sfid = (w[1] >> 2) & 0x7u;
	if (sfid < 1 || sfid > 5 || tow_count > 100799u)
		return -1;

	uint32_t how_tow = tow_count * 6u;
	if (out_how_tow) *out_how_tow = how_tow;
	if (out_sfid) *out_sfid = sfid;

	if (sfid == 1) {
		uint16_t week10 = (uint16_t)((w[2] >> 14) & 0x3ffu);
		uint8_t health  = (uint8_t)((w[2] >> 2) & 0x3fu);
		uint16_t iodc   = (uint16_t)(((w[2] & 0x3u) << 8) | ((w[7] >> 16) & 0xffu));
		double toc      = (double)(w[7] & 0xffffu) * 16.0;
		if (toc >= SECS_PER_WEEK)
			return -1;

		acc->week10   = week10;
		acc->health   = health;
		acc->iodc     = iodc;
		acc->tgd      = (double)sign_ext(w[6] & 0xffu, 8) * pow2d(-31);
		acc->toc      = toc;
		acc->af2      = (double)sign_ext((w[8] >> 16) & 0xffu, 8) * pow2d(-55);
		acc->af1      = (double)sign_ext(w[8] & 0xffffu, 16) * pow2d(-43);
		acc->af0      = (double)sign_ext((w[9] >> 2) & 0x3fffffu, 22) * pow2d(-31);
		acc->have_sf1 = (health == 0);

		uint32_t full_week = gps_unwrap_week(acc->week10, iono ? iono->leap_sec : GPS_LEAP_SECS);
		if (out_week && health == 0) *out_week = full_week;
		if (debug) {
			fprintf(stderr, "[SF1] PRN%02u wk=%u hlth=%u iodc=%u toc=%.0f af0=%.3e af1=%.3e\n",
				prn, full_week, acc->health, acc->iodc, acc->toc, acc->af0, acc->af1);
		}
		if (health != 0)
			return -1;
	} else if (sfid == 2) {
		double toe = (double)((w[9] >> 8) & 0xffffu) * 16.0;
		if (toe >= SECS_PER_WEEK)
			return -1;

		acc->iode2    = (uint8_t)((w[2] >> 16) & 0xffu);
		acc->crs      = (double)sign_ext(w[2] & 0xffffu, 16) * pow2d(-5);
		acc->delta_n  = (double)sign_ext((w[3] >> 8) & 0xffffu, 16) * pow2d(-43) * GPS_PI;
		uint32_t m0u  = ((w[3] & 0xffu) << 24) | w[4];
		acc->m0       = (double)(int32_t)m0u * pow2d(-31) * GPS_PI;
		acc->cuc      = (double)sign_ext((w[5] >> 8) & 0xffffu, 16) * pow2d(-29);
		uint32_t eu   = ((w[5] & 0xffu) << 24) | w[6];
		acc->e        = (double)eu * pow2d(-33);
		acc->cus      = (double)sign_ext((w[7] >> 8) & 0xffffu, 16) * pow2d(-29);
		uint32_t sau  = ((w[7] & 0xffu) << 24) | w[8];
		acc->sqrt_a   = (double)sau * pow2d(-19);
		acc->toe      = toe;
		acc->have_sf2 = true;

		if (debug) {
			fprintf(stderr, "[SF2] PRN%02u iode=%u sqrtA=%.3f e=%.8f toe=%.0f\n",
				prn, acc->iode2, acc->sqrt_a, acc->e, acc->toe);
		}
	} else if (sfid == 3) {
		acc->cic      = (double)sign_ext((w[2] >> 8) & 0xffffu, 16) * pow2d(-29);
		uint32_t om0u = ((w[2] & 0xffu) << 24) | w[3];
		acc->omega0   = (double)(int32_t)om0u * pow2d(-31) * GPS_PI;
		acc->cis      = (double)sign_ext((w[4] >> 8) & 0xffffu, 16) * pow2d(-29);
		uint32_t i0u  = ((w[4] & 0xffu) << 24) | w[5];
		acc->i0       = (double)(int32_t)i0u * pow2d(-31) * GPS_PI;
		acc->crc      = (double)sign_ext((w[6] >> 8) & 0xffffu, 16) * pow2d(-5);
		uint32_t wu   = ((w[6] & 0xffu) << 24) | w[7];
		acc->w        = (double)(int32_t)wu * pow2d(-31) * GPS_PI;
		acc->omegadot = (double)sign_ext(w[8] & 0xffffffu, 24) * pow2d(-43) * GPS_PI;
		acc->iode3    = (uint8_t)((w[9] >> 16) & 0xffu);
		acc->idot     = (double)sign_ext((w[9] >> 2) & 0x3fffu, 14) * pow2d(-43) * GPS_PI;
		acc->have_sf3 = true;

		if (debug) {
			fprintf(stderr, "[SF3] PRN%02u iode=%u i0=%.5f om0=%.5f w=%.5f\n",
				prn, acc->iode3, acc->i0, acc->omega0, acc->w);
		}
	} else if (sfid == 4 && iono) {
		uint8_t data_id = (uint8_t)((w[2] >> 22) & 0x3u);
		uint8_t sv_id   = (uint8_t)((w[2] >> 16) & 0x3fu);
		if (data_id == 1 && sv_id == 56) {
			/* Page 18: broadcast Klobuchar ionospheric model & delta_t_LS */
			iono->a[0] = (double)sign_ext((w[2] >> 8) & 0xffu, 8) * pow2d(-30);
			iono->a[1] = (double)sign_ext(w[2] & 0xffu, 8) * pow2d(-27);
			iono->a[2] = (double)sign_ext((w[3] >> 16) & 0xffu, 8) * pow2d(-24);
			iono->a[3] = (double)sign_ext((w[3] >> 8) & 0xffu, 8) * pow2d(-24);
			iono->b[0] = (double)sign_ext(w[3] & 0xffu, 8) * pow2d(11);
			iono->b[1] = (double)sign_ext((w[4] >> 16) & 0xffu, 8) * pow2d(14);
			iono->b[2] = (double)sign_ext((w[4] >> 8) & 0xffu, 8) * pow2d(16);
			iono->b[3] = (double)sign_ext(w[4] & 0xffu, 8) * pow2d(16);
			int32_t dt_ls = sign_ext((w[8] >> 16) & 0xffu, 8);
			if (dt_ls >= 10 && dt_ls <= 50)
				iono->leap_sec = dt_ls;
			iono->broadcast = true;
			if (debug)
				fprintf(stderr, "[SF4/P18] Broadcast Klobuchar + leap=%llds\n",
					(long long)iono->leap_sec);
		}
	}

	/* Assemble complete ephemeris when SF1+SF2+SF3 match. */
	if (acc->have_sf1 && acc->have_sf2 && acc->have_sf3 &&
	    acc->iode2 == acc->iode3 && acc->iode2 == (acc->iodc & 0xffu)) {
		if (acc->health == 0 && acc->sqrt_a > 4900.0 && acc->sqrt_a < 5300.0 && acc->e < 0.1) {
			uint32_t full_week = gps_unwrap_week(acc->week10,
							     iono ? iono->leap_sec : GPS_LEAP_SECS);
			bool changed = (!eph->valid || acc->last_eph_iode != (int)acc->iode2);
			eph->valid    = true;
			eph->svid     = prn;
			eph->gps_hour = (uint32_t)(((double)full_week * SECS_PER_WEEK + acc->toe) / 3600.0);
			eph->toc      = acc->toc;
			eph->af0      = acc->af0;
			eph->af1      = acc->af1;
			eph->af2      = acc->af2;
			eph->toe      = acc->toe;
			eph->sqrt_a   = acc->sqrt_a;
			eph->e        = acc->e;
			eph->m0       = acc->m0;
			eph->i0       = acc->i0;
			eph->omega0   = acc->omega0;
			eph->w        = acc->w;
			eph->delta_n  = acc->delta_n;
			eph->omegadot = acc->omegadot;
			eph->idot     = acc->idot;
			eph->crc      = acc->crc;
			eph->crs      = acc->crs;
			eph->cuc      = acc->cuc;
			eph->cus      = acc->cus;
			eph->cic      = acc->cic;
			eph->cis      = acc->cis;
			acc->last_eph_iode = (int)acc->iode2;
			if (debug && changed)
				fprintf(stderr, "[EPH] PRN%02u complete (iode=%u, toe=%.0f, wk=%u)\n",
					prn, acc->iode2, acc->toe, full_week);
			return 1;
		}
	}
	return 0;
}

/* =========================================================================
 * CG2900 H:4 Channel 0x09 + GloNav STE-U 6-bit Framing
 * ========================================================================= */

static int hci_up(void)
{
	int s = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);

	if (s < 0)
		return -1;
	int rc = ioctl(s, HCIDEVUP, 0);
	close(s);
	return (rc == 0 || errno == EALREADY) ? 0 : -1;
}

static int send_gnss(int fd, uint8_t opcode, const uint8_t *data, size_t len)
{
	uint8_t pkt[1030];

	if (len > 1024)
		return -1;
	pkt[0] = opcode;
	pkt[1] = (uint8_t)(len & 0xff);
	pkt[2] = (uint8_t)((len >> 8) & 0xff);
	if (len)
		memcpy(pkt + 3, data, len);
	return (int)write(fd, pkt, 3 + len);
}

static int wait_ack(int fd, int timeout_ms)
{
	uint64_t end = now_ms() + (uint64_t)timeout_ms;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	uint8_t buf[2048];

	while (now_ms() < end && !g_stop) {
		int w = (int)(end - now_ms());
		if (w <= 0 || poll(&pfd, 1, w) <= 0)
			break;
		int n = (int)read(fd, buf, sizeof(buf));
		if (n <= 0)
			break;
		if (n >= 3 && buf[0] == 0x03)
			return n > 3 ? buf[3] : 0;
	}
	return -1;
}

static int dec6(const char *s, size_t slen, uint8_t *out, size_t max_out)
{
	uint32_t bits = 0;
	int nbits = 0, nout = 0;

	for (size_t i = 0; i < slen; i++) {
		uint32_t v = (uint32_t)(s[i] - 0x30) & 0x3fu;
		bits = (bits << 6) | v;
		nbits += 6;
		while (nbits >= 8 && (size_t)nout < max_out) {
			nbits -= 8;
			out[nout++] = (uint8_t)((bits >> nbits) & 0xffu);
		}
	}
	return nout;
}

static int enc6(const uint8_t *in, size_t len, char *out)
{
	uint8_t tmp[256];
	size_t plen = len;

	if (plen + 3 > sizeof(tmp))
		return -1;
	memcpy(tmp, in, len);
	while (plen % 3 != 0)
		tmp[plen++] = 0;

	int o = 0;
	for (size_t i = 0; i < plen; i += 3) {
		uint32_t v = ((uint32_t)tmp[i] << 16) |
			     ((uint32_t)tmp[i + 1] << 8) |
			     (uint32_t)tmp[i + 2];
		out[o++] = (char)(0x30 + ((v >> 18) & 0x3f));
		out[o++] = (char)(0x30 + ((v >> 12) & 0x3f));
		out[o++] = (char)(0x30 + ((v >> 6) & 0x3f));
		out[o++] = (char)(0x30 + (v & 0x3f));
	}
	out[o] = '\0';
	return o;
}

static uint8_t sum8(const char *s, size_t len)
{
	uint8_t sum = 0;

	for (size_t i = 0; i < len; i++)
		sum += (uint8_t)s[i];
	return sum;
}

/* Per-epoch STE-U builder (matching lbsd 0x4a5f2..0x4b666):
 * Concatenates {N}, optional {A}/{V}/{Z 'G'}/{Z 'S'} acquisition assistance,
 * and optional COMD 4 transition into <= 1024-byte H:4 opcode 0x01 write(s).
 */
typedef struct {
	char buf[2048];
	size_t len;
} steu_batch_t;

static void batch_append(steu_batch_t *b, const char *s, size_t n)
{
	if (b->len + n < sizeof(b->buf)) {
		memcpy(b->buf + b->len, s, n);
		b->len += n;
	}
}

static void batch_append_steu(steu_batch_t *b, char tag, const uint8_t *raw, size_t rlen)
{
	char b6[128], body[136], msg[144];

	if (enc6(raw, rlen, b6) < 0)
		return;
	int blen = snprintf(body, sizeof(body), "%c%s", tag, b6);
	int mlen = snprintf(msg, sizeof(msg), "{%s}%02X\n", body, sum8(body, (size_t)blen));
	if (mlen > 0)
		batch_append(b, msg, (size_t)mlen);
}

static void batch_append_next(steu_batch_t *b, uint32_t next_ttick, uint32_t period_ms)
{
	/* lbsd 0x4b05c: raw[0..3]=next_ttick (cur+period), raw[4..7]=period_ms, raw[8]=0 */
	uint8_t raw[9] = {
		(uint8_t)(next_ttick >> 24), (uint8_t)(next_ttick >> 16),
		(uint8_t)(next_ttick >> 8),  (uint8_t)next_ttick,
		(uint8_t)(period_ms >> 24),  (uint8_t)(period_ms >> 16),
		(uint8_t)(period_ms >> 8),   (uint8_t)period_ms,
		0
	};
	batch_append_steu(b, 'N', raw, sizeof(raw));
}

static void batch_flush(steu_batch_t *b, int fd)
{
	size_t off = 0;

	while (off < b->len) {
		size_t chunk = b->len - off;
		if (chunk > 1024)
			chunk = 1024;
		send_gnss(fd, 0x01, (const uint8_t *)(b->buf + off), chunk);
		off += chunk;
	}
	b->len = 0;
}

static int send_comd_nowait(int fd, const char *body)
{
	char tmp[240], line[256];
	int tlen = snprintf(tmp, sizeof(tmp), "%s ", body);
	int n = snprintf(line, sizeof(line), "#%s&%02X\r\n", tmp, sum8(tmp, (size_t)tlen));

	return send_gnss(fd, 0x01, (const uint8_t *)line, (size_t)n);
}

static int send_comd(int fd, const char *body)
{
	send_comd_nowait(fd, body);
	return wait_ack(fd, 500);
}

static void drain_startup(int fd, int duration_ms)
{
	uint64_t end = now_ms() + (uint64_t)duration_ms;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	uint8_t buf[2048];

	while (now_ms() < end && !g_stop) {
		int w = (int)(end - now_ms());
		if (w <= 0 || poll(&pfd, 1, w) <= 0)
			break;
		if (read(fd, buf, sizeof(buf)) <= 0)
			break;
	}
}

static int cg2900_power_on(const char *dev, const char *patch_path, const char *comd_list)
{
	if (hci_up() < 0) {
		perror("hci_up");
		return -1;
	}
	int fd = open(dev, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "cg2900-gnss: open %s: %s\n", dev, strerror(errno));
		return -1;
	}

	uint8_t en = 0x00;
	send_gnss(fd, 0xfe, &en, 1);
	drain_startup(fd, 1000);

	const char *pp = patch_path;
	FILE *pf = pp ? fopen(pp, "rb") : NULL;
	if (!pf && !patch_path) {
		pf = fopen(DEFAULT_PATCH_1, "rb");
		pp = DEFAULT_PATCH_1;
		if (!pf) {
			pf = fopen(DEFAULT_PATCH_2, "rb");
			pp = DEFAULT_PATCH_2;
		}
	}
	if (!pf) {
		fprintf(stderr, "cg2900-gnss: cannot open patch %s: %s\n",
			pp ? pp : "(none)", strerror(errno));
		close(fd);
		return -1;
	}
	char buf[512];
	int sent = 0, acks = 0;
	while (fgets(buf, sizeof(buf), pf)) {
		if (strncmp(buf, "HEAD ", 5) == 0)
			continue;
		send_gnss(fd, 0x01, (const uint8_t *)buf, strlen(buf));
		sent++;
		if (wait_ack(fd, 500) == 1)
			acks++;
	}
	fclose(pf);
	fprintf(stderr, "cg2900-gnss: patch %s uploaded (%d/%d ACKs)\n", pp, acks, sent);

	if (comd_list && comd_list[0]) {
		char cmds[512];
		strncpy(cmds, comd_list, sizeof(cmds) - 1);
		cmds[sizeof(cmds) - 1] = '\0';
		for (char *tok = strtok(cmds, ";"); tok; tok = strtok(NULL, ";")) {
			while (*tok == ' ')
				tok++;
			if (!*tok)
				continue;
			int ack = send_comd(fd, tok);
			if (ack != 1)
				fprintf(stderr, "cg2900-gnss: '%s' ACK=%d\n", tok, ack);
		}
	}
	return fd;
}

static void cg2900_power_off(int fd)
{
	if (fd < 0)
		return;
	uint8_t dis = 0x01;
	send_gnss(fd, 0xfe, &dis, 1);
	wait_ack(fd, 500);
	close(fd);
}

/* =========================================================================
 * Epoch State, PVT Solve & NMEA-0183 Emission
 * ========================================================================= */

typedef struct {
	uint8_t chan;
	uint8_t sv;
	uint8_t snr;       /* raw[2]: true C/N0 in dB-Hz */
	uint8_t jnr;       /* raw[3]: Jammer-to-Noise Ratio (0..99) */
	int32_t dopp_raw;
	uint16_t cms;
	uint16_t chips;
	uint16_t cfrac;
	double t_tx_mod;   /* seconds modulo 1.500 s */
} rmch_meas_t;

typedef struct {
	uint8_t sv;
	uint8_t snr;
} gsv_entry_t;

typedef struct {
	int ugnss_fd;
	bool emit_stdout;
	bool debug;
	bool dynamic_comd;

	gkiw_iono_t iono;
	gps_ephem_t ephs[MAX_GPS_SV + 1];
	sf_accum_t sf[MAX_GPS_SV + 1];
	uint8_t chan_sv[64];

	bool have_seed;
	double seed_lat, seed_lon, seed_alt;
	pvt_sol_t sol;
	vel_sol_t vel;

	uint32_t cur_ttick;
	uint32_t gps_week;
	bool have_week;
	int last_tracked_svs;

	rmch_meas_t rmch[MAX_EPOCH_SV];
	int n_rmch;
	gsv_entry_t gsv[MAX_EPOCH_SV];
	int n_gsv;
} solver_ctx_t;

/* Build lbsd-exact {N} + {A}/{V}/{Z 'G'}/{Z 'S'} acquisition assistance burst
 * (0x4b05c, 0x4b0d0, 0x4b1d2, 0x4b51a) from preloaded RINEX / decoded ephemeris
 * and coarse position (--init-lat/--init-lon or previous fix).
 */
typedef struct {
	uint8_t prn;
	double el_deg;
	double az_deg;
	double dop_hz;
	double range_s;
} aa_sv_t;

static int cmp_aa_sv_elev_desc(const void *a, const void *b)
{
	double ea = ((const aa_sv_t *)a)->el_deg;
	double eb = ((const aa_sv_t *)b)->el_deg;

	return (eb > ea) - (eb < ea);
}

static void send_epoch_burst(solver_ctx_t *ctx, int fd, uint32_t cur_ttick,
			     int *last_sens, bool allow_sens_cmd)
{
	steu_batch_t b = { .len = 0 };
	uint32_t period_ms = 1000u;
	uint32_t next_ttick = cur_ttick + period_ms;

	batch_append(&b, "\r\n", 2);
	batch_append_next(&b, next_ttick, period_ms);

	/* Determine coarse position for Doppler + visible-SV assistance. */
	bool have_pos = ctx->sol.valid || ctx->have_seed;
	if (have_pos) {
		double rx_ecef[3], lat = 0.0, lon = 0.0;
		uint8_t pos_state = 1;
		if (ctx->sol.valid) {
			memcpy(rx_ecef, ctx->sol.ecef, sizeof(rx_ecef));
			lat = ctx->sol.lat;
			lon = ctx->sol.lon;
			pos_state = 3;
		} else {
			gkiw_lla_to_ecef(ctx->seed_lat, ctx->seed_lon,
					 ctx->seed_alt, rx_ecef);
			lat = ctx->seed_lat;
			lon = ctx->seed_lon;
		}

		/* Target GPS TOW at next_ttick (prefer live decoded HOW_TOW when available). */
		double rx_tow = 0.0;
		time_t now = time(NULL);
		int64_t gps_sec = (int64_t)now - GPS_EPOCH_UNIX + ctx->iono.leap_sec;
		rx_tow = fmod((double)gps_sec, SECS_PER_WEEK);
		if (rx_tow < 0.0)
			rx_tow += SECS_PER_WEEK;

		int16_t tcxo_err_hz = 0;
		uint16_t tcxo_unc_hz = 3500u;
		if (ctx->vel.valid) {
			double te = ctx->vel.tcxo_hz;
			if (te > -30000.0 && te < 30000.0) {
				tcxo_err_hz = (int16_t)llround(te);
				tcxo_unc_hz = 3500u;
			}
		}

		aa_sv_t vis[MAX_GPS_SV];
		int n_vis = 0;
		bool in_vis[MAX_GPS_SV + 1] = {0};

		for (int prn = 1; prn <= MAX_GPS_SV; prn++) {
			if (!ctx->ephs[prn].valid)
				continue;
			sv_pos_t sp;
			gkiw_gps_propagate_sv(&ctx->ephs[prn], rx_tow, &sp);
			if (!sp.valid)
				continue;
			gkiw_compute_el_az_doppler(rx_ecef, lat, lon, &sp);
			if (sp.el_deg < 0.0)
				continue;
			double dx = sp.x - rx_ecef[0];
			double dy = sp.y - rx_ecef[1];
			double dz = sp.z - rx_ecef[2];
			double rng_m = sqrt(dx * dx + dy * dy + dz * dz);

			vis[n_vis].prn = (uint8_t)prn;
			vis[n_vis].el_deg = sp.el_deg;
			vis[n_vis].az_deg = sp.az_deg;
			/* lbsd 0x64e24: apparent Doppler includes -tcxo_err_hz */
			vis[n_vis].dop_hz = sp.doppler_hz - (double)tcxo_err_hz;
			vis[n_vis].range_s = rng_m / GPS_C;
			n_vis++;
		}

		if (n_vis > 0) {
			qsort(vis, (size_t)n_vis, sizeof(vis[0]), cmp_aa_sv_elev_desc);
			if (n_vis > 16)
				n_vis = 16; /* lbsd max GPS AA entries */

			for (int i = 0; i < n_vis; i++)
				in_vis[vis[i].prn] = true;

			/* {A...} DBAA header (30 B, lbsd 0x4b0d0) */
			uint32_t tow_ms = (uint32_t)llround(fmod(rx_tow, SECS_PER_WEEK) * 1000.0);
			uint8_t a_raw[30];
			memset(a_raw, 0, sizeof(a_raw));
			a_raw[0]  = (uint8_t)(next_ttick >> 24);
			a_raw[1]  = (uint8_t)(next_ttick >> 16);
			a_raw[2]  = (uint8_t)(next_ttick >> 8);
			a_raw[3]  = (uint8_t)next_ttick;
			a_raw[4]  = (uint8_t)(tcxo_unc_hz >> 8);
			a_raw[5]  = (uint8_t)tcxo_unc_hz;
			a_raw[6]  = 0xff; a_raw[7]  = 0xff;
			a_raw[8]  = 0xff; a_raw[9]  = 0xff;
			a_raw[10] = 0xff; a_raw[11] = 0xff;
			a_raw[12] = (uint8_t)((tcxo_err_hz >> 8) & 0xff);
			a_raw[13] = (uint8_t)(tcxo_err_hz & 0xff);
			a_raw[14] = 0xff; a_raw[15] = 0xff;
			a_raw[16] = 0x00; a_raw[17] = 0x00;
			a_raw[18] = 16;   /* max GPS AA entries */
			a_raw[19] = 0xff;
			a_raw[20] = pos_state;
			a_raw[21] = 1;    /* pos_valid / aa_valid */
			a_raw[22] = (uint8_t)n_vis;
			a_raw[23] = (uint8_t)(tow_ms >> 24);
			a_raw[24] = (uint8_t)(tow_ms >> 16);
			a_raw[25] = (uint8_t)(tow_ms >> 8);
			a_raw[26] = (uint8_t)tow_ms;
			a_raw[27] = 1;    /* time_acc_level */
			batch_append_steu(&b, 'A', a_raw, sizeof(a_raw));

			/* N x {V...} AASV entries (24 B each, lbsd 0x4b1d2) */
			for (int i = 0; i < n_vis; i++) {
				int32_t dop_i = (int32_t)llround(vis[i].dop_hz);
				if (dop_i > 32767) dop_i = 32767;
				if (dop_i < -32768) dop_i = -32768;

				double t_tx = rx_tow - vis[i].range_s;
				if (t_tx < 0.0) t_tx += SECS_PER_WEEK;
				int32_t ep15 = (int32_t)floor(t_tx / CG2900_CMS_MOD_S);
				double rem = t_tx - (double)ep15 * CG2900_CMS_MOD_S;
				uint32_t chips_tot = (uint32_t)llround(rem * CG2900_CA_CHIP_RATE);
				uint16_t cms = (uint16_t)((chips_tot / 1023u) % 1500u);
				uint16_t chips = (uint16_t)(chips_tot % 1023u);
				int8_t el_i = (int8_t)lrint(vis[i].el_deg);
				uint8_t az_i = (uint8_t)lrint(fmod(vis[i].az_deg + 360.0, 360.0) / 2.0);
				if (az_i > 180) az_i = 180;

				uint8_t v_raw[24];
				memset(v_raw, 0, sizeof(v_raw));
				v_raw[0]  = vis[i].prn;
				v_raw[1]  = 0x10; /* inview=1, code_unc_class=0 (full 1023-chip search) */
				v_raw[2]  = (uint8_t)((dop_i >> 8) & 0xff);
				v_raw[3]  = (uint8_t)(dop_i & 0xff);
				v_raw[4]  = (uint8_t)((ep15 >> 16) & 0xff);
				v_raw[5]  = (uint8_t)((ep15 >> 8) & 0xff);
				v_raw[6]  = (uint8_t)(ep15 & 0xff);
				v_raw[7]  = (uint8_t)(cms >> 8);
				v_raw[8]  = (uint8_t)cms;
				v_raw[9]  = (uint8_t)(chips >> 8);
				v_raw[10] = (uint8_t)chips;
				v_raw[11] = 0x00;
				v_raw[12] = (uint8_t)(tcxo_unc_hz >> 8);
				v_raw[13] = (uint8_t)tcxo_unc_hz;
				v_raw[14] = (uint8_t)(512u >> 8);
				v_raw[15] = (uint8_t)(512u & 0xff);
				v_raw[16] = 0x00; v_raw[17] = 0x00;
				v_raw[18] = 0xff;
				v_raw[19] = (uint8_t)el_i;
				v_raw[20] = az_i;
				/* v_raw[21..23] = tow_assist = 0 */
				batch_append_steu(&b, 'V', v_raw, sizeof(v_raw));
			}

			/* {Z 'G'...} GPS visible/other PRN list (lbsd 0x4b51a) */
			uint8_t zg[36];
			memset(zg, 0, sizeof(zg));
			size_t zo = 0;
			zg[zo++] = 'G';
			zg[zo++] = (uint8_t)n_vis;
			for (int i = 0; i < n_vis && zo < sizeof(zg) - 1; i++)
				zg[zo++] = vis[i].prn;
			size_t n_other_pos = zo++;
			uint8_t n_other = 0;
			for (int prn = 1; prn <= MAX_GPS_SV && zo < sizeof(zg); prn++) {
				if (!in_vis[prn]) {
					zg[zo++] = (uint8_t)prn;
					n_other++;
				}
			}
			zg[n_other_pos] = n_other;
			size_t zg_len = ((zo + 2) / 3) * 3;
			if (zg_len > sizeof(zg)) zg_len = sizeof(zg);
			batch_append_steu(&b, 'Z', zg, zg_len);

			/* {Z 'S'...} empty SBAS list */
			const uint8_t zs[3] = { 'S', 0x00, 0x00 };
			batch_append_steu(&b, 'Z', zs, sizeof(zs));

			if (ctx->debug && (cur_ttick / 1000u) % 10u == 0u) {
				fprintf(stderr, "[AA] sent %d GPS SVs (top: PRN%02u el=%.0f dopp=%+.0fHz, tcxo_unc=%uHz)\n",
					n_vis, vis[0].prn, vis[0].el_deg, vis[0].dop_hz, tcxo_unc_hz);
			}
		}
	}

	if (allow_sens_cmd) {
		int sens = (ctx->last_tracked_svs >= 6) ? 0 : 1;
		if (sens != *last_sens) {
			*last_sens = sens;
			char tmp[40], line[56];
			int tlen = snprintf(tmp, sizeof(tmp), "COMD 4 %d 4 ", sens);
			int n = snprintf(line, sizeof(line), "#%s&%02X\r\n",
					 tmp, sum8(tmp, (size_t)tlen));
			if (n > 0)
				batch_append(&b, line, (size_t)n);
		}
	}

	batch_append(&b, "\r\n", 2);
	batch_flush(&b, fd);
}


static void emit_nmea(const solver_ctx_t *ctx, const char *fmt, ...)
{
	char body[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);

	if (ctx->ugnss_fd >= 0)
		gkiw_nmea_emit_fd(ctx->ugnss_fd, "%s", body);
	if (ctx->emit_stdout)
		gkiw_nmea_emit_stream(stdout, "%s", body);
}

static void gsv_record(solver_ctx_t *ctx, uint8_t sv, uint8_t snr)
{
	if (sv < 1 || sv > MAX_GPS_SV || snr == 0)
		return;
	for (int i = 0; i < ctx->n_gsv; i++) {
		if (ctx->gsv[i].sv == sv) {
			if (snr > ctx->gsv[i].snr)
				ctx->gsv[i].snr = snr;
			return;
		}
	}
	if (ctx->n_gsv < MAX_EPOCH_SV) {
		ctx->gsv[ctx->n_gsv].sv = sv;
		ctx->gsv[ctx->n_gsv].snr = snr;
		ctx->n_gsv++;
	}
}

static double estimate_sv_tow(const solver_ctx_t *ctx, const rmch_meas_t *m, bool *exact)
{
	const sf_accum_t *acc = &ctx->sf[m->sv];

	if (acc->have_tow) {
		double dt_s = (double)(int32_t)(ctx->cur_ttick - acc->last_sf_ttick) * 1e-3;
		if (dt_s >= -2.0 && dt_s < 14400.0) {
			/* Subframe arrives ~0.5 s after end-of-subframe HOW_TOW boundary;
			 * centering on +0.5 s keeps the mod-1.5 s snap safe for [-0.25, +1.25] s.
			 */
			double est = (double)acc->last_how_tow + 0.5 + dt_s;
			/* Align fractional part modulo 1.5 s to the measured RMCH code phase. */
			double est_mod = fmod(est, CG2900_CMS_MOD_S);
			if (est_mod < 0.0)
				est_mod += CG2900_CMS_MOD_S;
			double corr = m->t_tx_mod - est_mod;
			if (corr > 0.5 * CG2900_CMS_MOD_S)
				corr -= CG2900_CMS_MOD_S;
			if (corr < -0.5 * CG2900_CMS_MOD_S)
				corr += CG2900_CMS_MOD_S;
			double tow = est + corr;
			if (tow < 0.0) tow += SECS_PER_WEEK;
			if (tow >= SECS_PER_WEEK) tow -= SECS_PER_WEEK;
			if (exact) *exact = true;
			return tow;
		}
	}

	/* Fallback to system wall clock (used when cold-starting with --rinex). */
	time_t now = time(NULL);
	int64_t gps_sec = (int64_t)now - GPS_EPOCH_UNIX + ctx->iono.leap_sec;
	double tow = fmod((double)gps_sec, SECS_PER_WEEK);
	if (tow < 0.0) tow += SECS_PER_WEEK;
	if (exact) *exact = false;
	return tow;
}

static void solve_and_emit_epoch(solver_ctx_t *ctx)
{
	bool have_tow_any = false;
	double ref_tow = 0.0;
	double ref_mod = 0.0;
	int ref_idx = -1;

	/* Pick an anchor SV with valid ephemeris (prefer one with decoded HOW_TOW
	 * and sane GPS L1 Doppler so RINEX preload never anchors on a CW spur). */
	for (int i = 0; i < ctx->n_rmch; i++) {
		uint8_t sv = ctx->rmch[i].sv;
		if (sv < 1 || sv > MAX_GPS_SV || !ctx->ephs[sv].valid)
			continue;
		double dop_hz = (double)ctx->rmch[i].dopp_raw / CG2900_DOPP_SCALE;
		if (fabs(dop_hz) > 6000.0)
			continue;
		bool exact = false;
		double tow = estimate_sv_tow(ctx, &ctx->rmch[i], &exact);
		if (ref_idx < 0 || (exact && !have_tow_any)) {
			ref_idx = i;
			ref_tow = tow;
			ref_mod = ctx->rmch[i].t_tx_mod;
			have_tow_any = exact;
		}
	}

	/* Build WLS observation arrays. */
	pvt_obs_t obs[MAX_EPOCH_SV];
	dop_obs_t d_obs[MAX_EPOCH_SV];
	int n_obs = 0, n_dop = 0;
	double sum_sv[3] = {0};

	if (ref_idx >= 0) {
		double t_rx_rel = ref_mod + 0.072; /* nominal ~21,600 km GPS flight time */
		for (int i = 0; i < ctx->n_rmch; i++) {
			const rmch_meas_t *m = &ctx->rmch[i];
			if (m->sv < 1 || m->sv > MAX_GPS_SV || !ctx->ephs[m->sv].valid)
				continue;

			double dop_hz = (double)m->dopp_raw / CG2900_DOPP_SCALE;
			if (fabs(dop_hz) > 6000.0)
				continue;

			/* Modulo-1.5 s relative transmit time difference vs anchor SV.
			 * All real GPS SVs visible from Earth lie within ~25 ms of each other;
			 * reject >40 ms outliers (un-synced false locks / spurs). */
			double dt_mod = m->t_tx_mod - ref_mod;
			if (dt_mod > 0.5 * CG2900_CMS_MOD_S)
				dt_mod -= CG2900_CMS_MOD_S;
			if (dt_mod < -0.5 * CG2900_CMS_MOD_S)
				dt_mod += CG2900_CMS_MOD_S;
			if (fabs(dt_mod) > 0.040)
				continue;

			double pr_m = (t_rx_rel - (ref_mod + dt_mod)) * GPS_C;
			bool exact_sv = false;
			double sv_tow = estimate_sv_tow(ctx, m, &exact_sv);
			if (!exact_sv)
				sv_tow = ref_tow + dt_mod;

			sv_pos_t sp;
			gkiw_gps_propagate_sv(&ctx->ephs[m->sv], sv_tow, &sp);
			if (!sp.valid)
				continue;
			gkiw_gps_propagate_sv(&ctx->ephs[m->sv], sv_tow - sp.clk_bias, &sp);
			if (!sp.valid)
				continue;

			double snr_w = (m->snr >= 15) ? (double)m->snr / 30.0 : 0.25;
			obs[n_obs].pr_m = pr_m;
			obs[n_obs].sv = sp;
			obs[n_obs].weight = snr_w * snr_w;
			obs[n_obs].sys = PVT_SYS_GPS;
			n_obs++;

			d_obs[n_dop].sv = sp;
			d_obs[n_dop].dop_hz = dop_hz;
			d_obs[n_dop].freq_hz = GPS_L1_FREQ;
			d_obs[n_dop].weight = snr_w;
			n_dop++;

			sum_sv[0] += sp.x;
			sum_sv[1] += sp.y;
			sum_sv[2] += sp.z;
		}
	}

	if (n_obs == 3 && ctx->debug && have_tow_any) {
		/* Debug-only 2D altitude-constrained estimate (never emitted as NMEA fix). */
		double alt_fix = ctx->have_seed ? ctx->seed_alt : 50.0;
		double x[4] = { ctx->sol.ecef[0], ctx->sol.ecef[1], ctx->sol.ecef[2], 0.0 };
		double r_prev = sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
		if (r_prev < 6.0e6 || r_prev > 7.0e6) {
			if (ctx->have_seed) {
				gkiw_lla_to_ecef(ctx->seed_lat, ctx->seed_lon, alt_fix, x);
			} else {
				double sr = sqrt(sum_sv[0] * sum_sv[0] + sum_sv[1] * sum_sv[1] + sum_sv[2] * sum_sv[2]);
				if (sr > 1.0) {
					double sc = (WGS84_A + alt_fix) / sr;
					x[0] = sum_sv[0] * sc;
					x[1] = sum_sv[1] * sc;
					x[2] = sum_sv[2] * sc;
				}
			}
		}
		bool ok2d = false;
		for (int it = 0; it < 16; it++) {
			double la = 0.0, lo = 0.0, al = 0.0;
			gkiw_ecef_to_lla(x, &la, &lo, &al);
			double lat_r = la * GPS_PI / 180.0, lon_r = lo * GPS_PI / 180.0;
			double sl = sin(lat_r), cl = cos(lat_r), so = sin(lon_r), co = cos(lon_r);
			double M[4][5] = {{0}};
			for (int i = 0; i < 3; i++) {
				double dx = obs[i].sv.x - x[0], dy = obs[i].sv.y - x[1], dz = obs[i].sv.z - x[2];
				double r0 = sqrt(dx * dx + dy * dy + dz * dz);
				double rot = GPS_OMEGA_E * (r0 / GPS_C);
				dx = (obs[i].sv.x + rot * obs[i].sv.y) - x[0];
				dy = (obs[i].sv.y - rot * obs[i].sv.x) - x[1];
				dz = obs[i].sv.z - x[2];
				double r = sqrt(dx * dx + dy * dy + dz * dz);
				if (r < 1e3) { ok2d = false; break; }
				double el = asin((cl * co * dx + cl * so * dy + sl * dz) / r);
				double az = atan2(-so * dx + co * dy, -sl * co * dx - sl * so * dy + cl * dz);
				double atmo = gkiw_tropo_saastamoinen(el, al)
					    + gkiw_iono_klobuchar(&ctx->iono, la, lo, el, az, ref_tow);
				double pred = r + x[3] - GPS_C * obs[i].sv.clk_bias + atmo;
				M[i][0] = -dx / r; M[i][1] = -dy / r; M[i][2] = -dz / r; M[i][3] = 1.0;
				M[i][4] = obs[i].pr_m - pred;
			}
			/* 4th constraint: true WGS-84 ellipsoidal normal (alt == alt_fix). */
			M[3][0] = cl * co; M[3][1] = cl * so; M[3][2] = sl; M[3][3] = 0.0;
			M[3][4] = alt_fix - al;
			/* Gaussian elimination (4x4). */
			ok2d = true;
			for (int c = 0; c < 4; c++) {
				int piv = c;
				for (int r = c + 1; r < 4; r++)
					if (fabs(M[r][c]) > fabs(M[piv][c])) piv = r;
				if (fabs(M[piv][c]) < 1e-12) { ok2d = false; break; }
				if (piv != c)
					for (int j = c; j < 5; j++) { double t = M[c][j]; M[c][j] = M[piv][j]; M[piv][j] = t; }
				double inv = 1.0 / M[c][c];
				for (int j = c; j < 5; j++) M[c][j] *= inv;
				for (int r = 0; r < 4; r++) {
					if (r == c) continue;
					double f = M[r][c];
					for (int j = c; j < 5; j++) M[r][j] -= f * M[c][j];
				}
			}
			if (!ok2d) break;
			for (int j = 0; j < 4; j++) x[j] += M[j][4];
			if (sqrt(M[0][4]*M[0][4] + M[1][4]*M[1][4] + M[2][4]*M[2][4]) < 1.0)
				break;
		}
		if (ok2d) {
			double la = 0.0, lo = 0.0, al = 0.0;
			gkiw_ecef_to_lla(x, &la, &lo, &al);
			if (isfinite(la) && isfinite(lo) && fabs(al) < 20000.0)
				fprintf(stderr, "[PVT-2D] lat=%.6f lon=%.6f alt=%.1f (3-SV debug est)\n", la, lo, al);
		}
	}

	if (n_obs >= 4) {
		double r_prev = sqrt(ctx->sol.ecef[0] * ctx->sol.ecef[0] +
				     ctx->sol.ecef[1] * ctx->sol.ecef[1] +
				     ctx->sol.ecef[2] * ctx->sol.ecef[2]);
		if (r_prev < 6.0e6 || r_prev > 7.0e6) {
			if (ctx->have_seed) {
				gkiw_lla_to_ecef(ctx->seed_lat, ctx->seed_lon,
						 ctx->seed_alt, ctx->sol.ecef);
			} else {
				/* Cold-start seed: visible SV centroid projected onto Earth radius. */
				double sr = sqrt(sum_sv[0] * sum_sv[0] +
						 sum_sv[1] * sum_sv[1] +
						 sum_sv[2] * sum_sv[2]);
				if (sr > 1.0) {
					double scale = WGS84_A / sr;
					ctx->sol.ecef[0] = sum_sv[0] * scale;
					ctx->sol.ecef[1] = sum_sv[1] * scale;
					ctx->sol.ecef[2] = sum_sv[2] * scale;
				}
			}
			ctx->sol.clk_bias_m = 0.0;
		}

		if (gkiw_solve_pvt_wls(obs, n_obs, ref_tow, &ctx->iono, &ctx->sol)) {
			gkiw_solve_vel_doppler(d_obs, n_dop, &ctx->sol, &ctx->vel);
			if (ctx->debug) {
				fprintf(stderr,
					"[PVT] FIX lat=%.6f lon=%.6f alt=%.1f n=%d hdop=%.2f spd=%.2f m/s tcxo=%.1f Hz\n",
					ctx->sol.lat, ctx->sol.lon, ctx->sol.alt,
					ctx->sol.num_used, ctx->sol.hdop,
					ctx->vel.valid ? ctx->vel.speed_mps : 0.0,
					ctx->vel.valid ? ctx->vel.tcxo_hz : 0.0);
			}
		} else {
			ctx->sol.valid = false;
			ctx->vel.valid = false;
		}
	} else {
		ctx->sol.valid = false;
		ctx->vel.valid = false;
	}

	/* Compute UTC timestamp (prefer live GPS week+TOW once decoded). */
	time_t utc_sec = time(NULL);
	if (ctx->have_week && have_tow_any) {
		double gps_unix = (double)GPS_EPOCH_UNIX +
				  (double)ctx->gps_week * SECS_PER_WEEK +
				  ref_tow - (double)ctx->iono.leap_sec;
		if (gps_unix > (double)GPS_EPOCH_UNIX)
			utc_sec = (time_t)llround(gps_unix);
	}
	struct tm gmt;
	gmtime_r(&utc_sec, &gmt);

	/* Emit NMEA-0183 sentences. */
	if (ctx->sol.valid) {
		double lat_dm = 0.0, lon_dm = 0.0;
		char ns = 'N', ew = 'E';
		gkiw_deg_to_nmea_dm(ctx->sol.lat, &lat_dm, &ns, 'N', 'S');
		gkiw_deg_to_nmea_dm(ctx->sol.lon, &lon_dm, &ew, 'E', 'W');
		double msl_m = ctx->sol.alt - ctx->sol.geoid_sep;
		double spd_kn = ctx->vel.valid ? ctx->vel.speed_mps * 1.94384449 : 0.0;
		double spd_kmh = ctx->vel.valid ? ctx->vel.speed_mps * 3.6 : 0.0;
		double cog = ctx->vel.valid ? ctx->vel.cog_deg : 0.0;

		emit_nmea(ctx, "GNGGA,%02d%02d%02d.000,%09.4f,%c,%010.4f,%c,1,%02d,%.2f,%.1f,M,%.1f,M,,",
			  gmt.tm_hour, gmt.tm_min, gmt.tm_sec,
			  lat_dm, ns, lon_dm, ew, ctx->sol.num_used, ctx->sol.hdop,
			  msl_m, ctx->sol.geoid_sep);
		emit_nmea(ctx, "GNRMC,%02d%02d%02d.000,A,%09.4f,%c,%010.4f,%c,%.2f,%.2f,%02d%02d%02d,,,A",
			  gmt.tm_hour, gmt.tm_min, gmt.tm_sec,
			  lat_dm, ns, lon_dm, ew, spd_kn, cog,
			  gmt.tm_mday, gmt.tm_mon + 1, (gmt.tm_year + 1900) % 100);
		emit_nmea(ctx, "GNVTG,%.2f,T,,M,%.2f,N,%.2f,K,A", cog, spd_kn, spd_kmh);
	} else {
		emit_nmea(ctx, "GNGGA,%02d%02d%02d.000,,,,,0,00,99.99,,M,,M,,",
			  gmt.tm_hour, gmt.tm_min, gmt.tm_sec);
		emit_nmea(ctx, "GNRMC,%02d%02d%02d.000,V,,,,,0.00,0.00,%02d%02d%02d,,,N",
			  gmt.tm_hour, gmt.tm_min, gmt.tm_sec,
			  gmt.tm_mday, gmt.tm_mon + 1, (gmt.tm_year + 1900) % 100);
	}

	emit_nmea(ctx, "GPGSA,A,%d,,,,,,,,,,,,,%.2f,%.2f,%.2f",
		  ctx->sol.valid ? 3 : 1,
		  ctx->sol.valid ? ctx->sol.pdop : 99.99,
		  ctx->sol.valid ? ctx->sol.hdop : 99.99,
		  ctx->sol.valid ? ctx->sol.vdop : 99.99);

	/* $GPGSV with el/az when position & ephemeris are available. */
	if (ctx->n_gsv == 0) {
		emit_nmea(ctx, "GPGSV,1,1,00");
	} else {
		bool have_pos = ctx->sol.valid || ctx->have_seed;
		double rx_ecef[3], p_lat = 0.0, p_lon = 0.0;
		if (ctx->sol.valid) {
			memcpy(rx_ecef, ctx->sol.ecef, sizeof(rx_ecef));
			p_lat = ctx->sol.lat;
			p_lon = ctx->sol.lon;
		} else if (ctx->have_seed) {
			gkiw_lla_to_ecef(ctx->seed_lat, ctx->seed_lon, ctx->seed_alt, rx_ecef);
			p_lat = ctx->seed_lat;
			p_lon = ctx->seed_lon;
		}

		double gsv_tow = ref_tow;
		if (ref_idx < 0) {
			int64_t gsec = (int64_t)utc_sec - GPS_EPOCH_UNIX + ctx->iono.leap_sec;
			gsv_tow = fmod((double)gsec, SECS_PER_WEEK);
			if (gsv_tow < 0.0)
				gsv_tow += SECS_PER_WEEK;
		}

		int nmsg = (ctx->n_gsv + 3) / 4;
		for (int m = 0; m < nmsg; m++) {
			char line[160];
			int off = snprintf(line, sizeof(line), "GPGSV,%d,%d,%02d",
					   nmsg, m + 1, ctx->n_gsv);
			for (int k = 0; k < 4 && (m * 4 + k) < ctx->n_gsv; k++) {
				int idx = m * 4 + k;
				uint8_t sv = ctx->gsv[idx].sv;
				int el = 0, az = 0;
				if (have_pos && ctx->ephs[sv].valid) {
					sv_pos_t sp;
					gkiw_gps_propagate_sv(&ctx->ephs[sv], gsv_tow, &sp);
					if (sp.valid) {
						gkiw_compute_el_az_doppler(rx_ecef, p_lat, p_lon, &sp);
						el = (int)(sp.el_deg > 0 ? sp.el_deg : 0);
						az = (int)sp.az_deg;
					}
				}
				off += snprintf(line + off, sizeof(line) - (size_t)off,
						",%02d,%02d,%03d,%02d",
						sv, el, az, ctx->gsv[idx].snr);
			}
			emit_nmea(ctx, "%s", line);
		}
	}

	ctx->last_tracked_svs = ctx->n_rmch;
	ctx->n_rmch = 0;
	ctx->n_gsv = 0;
}

static int process_steu_line(solver_ctx_t *ctx, const char *line, int len,
			     uint32_t *out_ttick)
{
	if (out_ttick)
		*out_ttick = 0;
	if (ctx->debug && len >= 5 && strncmp(line, "#INFO", 5) == 0) {
		fprintf(stderr, "%.*s\n", len, line);
		return 0;
	}
	const char *start = memchr(line, '{', (size_t)len);
	if (!start)
		return 0;
	len -= (int)(start - line);
	line = start;
	if (len < 5)
		return 0;
	const char *end = memchr(line, '}', (size_t)len);
	if (!end || (end - line) + 3 > len)
		return 0;

	char tag = line[1];
	uint8_t want = (uint8_t)strtoul(end + 1, NULL, 16);
	uint8_t got = sum8(line + 1, (size_t)(end - (line + 1)));
	if (got != want) {
		if (ctx->debug)
			fprintf(stderr, "[CSERR] %c got=%02X want=%02X\n", tag, got, want);
		return 0;
	}

	uint8_t raw[64];
	int rlen = dec6(line + 2, (size_t)(end - (line + 2)), raw, sizeof(raw));

	if (tag == 'R' && rlen >= 5) {
		ctx->cur_ttick = ((uint32_t)raw[1] << 24) | ((uint32_t)raw[2] << 16) |
				 ((uint32_t)raw[3] << 8) | raw[4];
		ctx->n_rmch = 0;
		ctx->n_gsv = 0;
	} else if (tag == 'H' && rlen >= 12) {
		uint8_t chan = raw[0], sv = raw[1], snr = raw[2], jnr = raw[3];
		if (chan < 64 && sv >= 1 && sv <= MAX_GPS_SV)
			ctx->chan_sv[chan] = sv;
		if (snr > 0 && jnr < snr)
			gsv_record(ctx, sv, snr);
	} else if (tag == 'M' && rlen >= 28) {
		/* Per lbsd GPS_ME_dec_RMCH_U (0x480f0) & NKSVRT_JNR (0x73442):
		 *   raw[2] = SNR (C/N0 in dB-Hz)
		 *   raw[3] = JNR (Jammer-to-Noise Ratio, 0..99)
		 */
		uint8_t chan = raw[0], sv = raw[1], snr = raw[2], jnr = raw[3];
		int32_t dopp = ((int32_t)raw[8] << 16) | ((int32_t)raw[9] << 8) | raw[10];
		if (dopp & 0x800000)
			dopp |= ~0xffffff;
		uint16_t cms = (uint16_t)((raw[22] << 8) | raw[23]);
		uint16_t chips = (uint16_t)((raw[24] << 8) | raw[25]);
		uint16_t cfrac = (uint16_t)((raw[26] << 8) | raw[27]);

		if (chan < 64 && sv >= 1 && sv <= MAX_GPS_SV)
			ctx->chan_sv[chan] = sv;
		if (snr > 0 && jnr < snr)
			gsv_record(ctx, sv, snr);

		if (ctx->debug) {
			fprintf(stderr,
				"[RMCH] ch=%2u sv=%2u snr=%2u jnr=%2u dopp=%d ms=%u chips=%u frac=%u\n",
				chan, sv, snr, jnr, dopp, cms, chips, cfrac);
		}

		if (sv >= 1 && sv <= MAX_GPS_SV && snr >= 15 && jnr < snr &&
		    (double)cms < CG2900_CMS_MOD_MS && chips < 1023 && cfrac < 10000 &&
		    ctx->n_rmch < MAX_EPOCH_SV) {
			rmch_meas_t *m = &ctx->rmch[ctx->n_rmch++];
			m->chan = chan;
			m->sv = sv;
			m->snr = snr;
			m->jnr = jnr;
			m->dopp_raw = dopp;
			m->cms = cms;
			m->chips = chips;
			m->cfrac = cfrac;
			m->t_tx_mod = (double)cms * 1e-3 +
				      ((double)chips + (double)cfrac / CG2900_CFRAC_SCALE) /
				      CG2900_CA_CHIP_RATE;
		}
	} else if (tag == 'F' && rlen >= 36) {
		uint8_t chan = raw[0], valid = raw[1], b3 = raw[3];
		uint8_t sv = (b3 >= 1 && b3 <= MAX_GPS_SV) ? b3 :
			     (chan < 64 ? ctx->chan_sv[chan] : 0);
		if (valid == 1 && sv >= 1 && sv <= MAX_GPS_SV) {
			/* raw[4] = sfid, raw[5] = page/flags, raw[6..35] = 30-byte GPS words */
			uint32_t how_tow = 0, sfid = 0, week = 0;
			int rc = gps_decode_sf_words(raw + 6, sv, &ctx->sf[sv],
						     &ctx->ephs[sv], &ctx->iono,
						     &how_tow, &sfid, &week, ctx->debug);
			if (rc >= 0) {
				double dt_s = (double)(int32_t)(ctx->cur_ttick - ctx->sf[sv].last_sf_ttick) * 1e-3;
				bool tow_ok = true;
				if (ctx->sf[sv].have_tow && dt_s >= 0.0 && dt_s < 600.0) {
					double exp_tow = (double)ctx->sf[sv].last_how_tow + dt_s;
					double err = fmod((double)how_tow - exp_tow, SECS_PER_WEEK);
					if (err > 302400.0) err -= SECS_PER_WEEK;
					if (err < -302400.0) err += SECS_PER_WEEK;
					if (fabs(err) > 12.0) {
						tow_ok = false;
						if (ctx->debug)
							fprintf(stderr, "[TOW-REJECT] PRN%02u got=%u exp=%.0f err=%.0fs\n",
								sv, how_tow, exp_tow, err);
					}
				}
				if (tow_ok) {
					ctx->sf[sv].have_tow = true;
					ctx->sf[sv].last_how_tow = how_tow;
					ctx->sf[sv].last_sf_ttick = ctx->cur_ttick;
					if (sfid == 1 && week >= 2048) {
						ctx->gps_week = week;
						ctx->have_week = true;
					}
				}
			}
		}
	} else if (tag == 'T' && rlen >= 16) {
		uint32_t tt = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) |
			      ((uint32_t)raw[2] << 8) | raw[3];
		ctx->cur_ttick = tt;
		solve_and_emit_epoch(ctx);
		if (out_ttick)
			*out_ttick = tt;
		return 1;
	}
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  --dev <path>        CG2900 GNSS device (default: /dev/cg2900_gnss)\n"
		"  --ugnss <path>      ugnss control device (default: /dev/ugnss)\n"
		"  --no-ugnss          Do not open /dev/ugnss (use with --stdout)\n"
		"  --stdout            Mirror NMEA-0183 sentences to stdout\n"
		"  --always-on         Start CG2900 immediately without waiting for OPEN\n"
		"  --patch <path>      ROM 748 patch file\n"
		"  --comd <cmds>       Semicolon-separated #COMD init commands\n"
		"  --rinex <path>      Optional RINEX v3/v4 nav file for cold start\n"
		"  --init-lat <deg>    Optional coarse seed latitude\n"
		"  --init-lon <deg>    Optional coarse seed longitude\n"
		"  --init-alt <m>      Optional coarse seed altitude\n"
		"  --debug             Log RMCH/SFCH/PVT diagnostics to stderr\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/cg2900_gnss";
	const char *ugnss_path = "/dev/ugnss";
	const char *patch_path = NULL;
	const char *comd_list = DEFAULT_COMD;
	const char *rinex_path = NULL;
	bool use_ugnss = true;
	bool always_on = false;

	solver_ctx_t ctx;
	memset(&ctx, 0, sizeof(ctx));
	for (int i = 0; i <= MAX_GPS_SV; i++)
		ctx.sf[i].last_eph_iode = -1;
	ctx.ugnss_fd = -1;
	ctx.dynamic_comd = true;
	gkiw_iono_init_default(&ctx.iono);

	static const struct option opts[] = {
		{ "dev",       required_argument, NULL, 'd' },
		{ "ugnss",     required_argument, NULL, 'u' },
		{ "no-ugnss",  no_argument,       NULL, 'n' },
		{ "stdout",    no_argument,       NULL, 's' },
		{ "always-on", no_argument,       NULL, 'a' },
		{ "patch",     required_argument, NULL, 'p' },
		{ "comd",      required_argument, NULL, 'c' },
		{ "rinex",     required_argument, NULL, 'r' },
		{ "init-lat",  required_argument, NULL, 'L' },
		{ "init-lon",  required_argument, NULL, 'O' },
		{ "init-alt",  required_argument, NULL, 'A' },
		{ "debug",     no_argument,       NULL, 'v' },
		{ "help",      no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};

	bool got_lat = false, got_lon = false;
	int ch;
	while ((ch = getopt_long(argc, argv, "d:u:nsap:c:r:vh", opts, NULL)) != -1) {
		switch (ch) {
		case 'd': dev = optarg; break;
		case 'u': ugnss_path = optarg; break;
		case 'n': use_ugnss = false; break;
		case 's': ctx.emit_stdout = true; break;
		case 'a': always_on = true; break;
		case 'p': patch_path = optarg; break;
		case 'c': comd_list = optarg; ctx.dynamic_comd = false; break;
		case 'r': rinex_path = optarg; break;
		case 'L': ctx.seed_lat = strtod(optarg, NULL); got_lat = true; break;
		case 'O': ctx.seed_lon = strtod(optarg, NULL); got_lon = true; break;
		case 'A': ctx.seed_alt = strtod(optarg, NULL); break;
		case 'v': ctx.debug = true; break;
		case 'h': usage(argv[0]); return 0;
		default:  usage(argv[0]); return 1;
		}
	}
	ctx.have_seed = (got_lat && got_lon);

	signal(SIGINT, handle_sig);
	signal(SIGTERM, handle_sig);

	if (rinex_path) {
		time_t now = time(NULL);
		double cur_gps = (double)((int64_t)now - GPS_EPOCH_UNIX + ctx.iono.leap_sec);
		int n = gkiw_rinex_load_file(rinex_path, cur_gps, &ctx.iono,
					     ctx.ephs, NULL, NULL, NULL, NULL, NULL, NULL);
		if (n < 0)
			fprintf(stderr, "cg2900-gnss: RINEX load failed: %s\n", strerror(-n));
	}

	if (use_ugnss) {
		ctx.ugnss_fd = open(ugnss_path, O_RDWR);
		if (ctx.ugnss_fd < 0) {
			fprintf(stderr, "cg2900-gnss: open %s: %s\n",
				ugnss_path, strerror(errno));
			return 1;
		}
		struct ugnss_create req = { .type = UGNSS_TYPE_NMEA, .flags = 0 };
		if (ioctl(ctx.ugnss_fd, UGNSS_IOCTL_CREATE, &req) < 0) {
			fprintf(stderr, "cg2900-gnss: UGNSS_IOCTL_CREATE: %s\n", strerror(errno));
			close(ctx.ugnss_fd);
			return 1;
		}
		__u32 id = 0;
		if (ioctl(ctx.ugnss_fd, UGNSS_IOCTL_GET_ID, &id) == 0)
			fprintf(stderr, "cg2900-gnss: registered /dev/gnss%u (NMEA)\n", id);
	}

	int gnss_fd = -1;
	int last_sens = 1; /* matches DEFAULT_COMD "COMD 4 1 4" */
	bool want_on = always_on;
	char line[1024];
	int llen = 0;

	while (!g_stop) {
		if (want_on && gnss_fd < 0) {
			gnss_fd = cg2900_power_on(dev, patch_path, comd_list);
			last_sens = 1;
			llen = 0;
			if (gnss_fd < 0) {
				if (always_on && !use_ugnss)
					break;
				sleep(2);
				continue;
			}
			fprintf(stderr, "cg2900-gnss: receiver active\n");
		} else if (!want_on && gnss_fd >= 0) {
			fprintf(stderr, "cg2900-gnss: suspending receiver\n");
			cg2900_power_off(gnss_fd);
			gnss_fd = -1;
		}

		struct pollfd pfds[2];
		int nfds = 0;
		int idx_ugnss = -1, idx_gnss = -1;
		if (ctx.ugnss_fd >= 0) {
			idx_ugnss = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = ctx.ugnss_fd, .events = POLLIN };
		}
		if (gnss_fd >= 0) {
			idx_gnss = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = gnss_fd, .events = POLLIN };
		}
		if (nfds == 0)
			break;

		int pr = poll(pfds, (nfds_t)nfds, 1000);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			break;
		}
		if (pr == 0)
			continue;

		if (idx_ugnss >= 0 && (pfds[idx_ugnss].revents & POLLIN)) {
			struct ugnss_event ev;
			ssize_t n = read(ctx.ugnss_fd, &ev, sizeof(ev));
			if (n == (ssize_t)sizeof(ev)) {
				if (ev.type == UGNSS_EV_OPEN)
					want_on = true;
				else if (ev.type == UGNSS_EV_CLOSE && !always_on)
					want_on = false;
			}
		}

		if (idx_gnss >= 0 && (pfds[idx_gnss].revents & (POLLIN | POLLHUP | POLLERR))) {
			uint8_t buf[2048];
			ssize_t n = read(gnss_fd, buf, sizeof(buf));
			if (n <= 0) {
				if (n < 0 && errno == EINTR)
					continue;
				fprintf(stderr, "cg2900-gnss: %s EOF/error\n", dev);
				cg2900_power_off(gnss_fd);
				gnss_fd = -1;
				continue;
			}
			if (n <= 3 || buf[0] != 0x02)
				continue;
			for (ssize_t i = 3; i < n; i++) {
				char c = (char)buf[i];
				if (c == '\r' || c == '\n') {
					if (llen > 0) {
						uint32_t tt = 0;
						line[llen] = '\0';
						if (process_steu_line(&ctx, line, llen, &tt) && tt > 0) {
							send_epoch_burst(&ctx, gnss_fd, tt, &last_sens,
									 ctx.dynamic_comd);
						}
						llen = 0;
					}
				} else if (llen < (int)sizeof(line) - 1) {
					line[llen++] = c;
				}
			}
		}
	}

	if (gnss_fd >= 0)
		cg2900_power_off(gnss_fd);
	if (ctx.ugnss_fd >= 0)
		close(ctx.ugnss_fd);
	return 0;
}
