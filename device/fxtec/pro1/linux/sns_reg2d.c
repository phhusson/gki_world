// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Qualcomm SNS_REG2_SVC (QRTR service 271:0 v2) server for the
 * F(x)tec Pro1 (MSM8998) SLPI sensor core.
 *
 * Serves persist:/sensors/sns.reg using the exact 99-group layout from
 * stock sensors.qti and 2-byte sns_common_resp_s_v01 TLV 0x02 responses.
 *
 * Quirks required for stock Pro1 slpi_v2.mbn:
 * - gid=2800 (0x0af0) is 4 bytes in sns.reg, but update_ssi_reg() reads
 *   bytes[10..11] as a reset GPIO (defaulting to AP GPIO 0, which is
 *   TZ-XPU-locked on Pro1 and resets the SoC). Pad to 12 bytes with
 *   reset_pin = 0xffff.
 * - gid=3329 (0x0d01) triggers the same TLMM_EAST GPIO 0 read; mask to 0xff.
 * - SLPI reads gid=2690 (0x0a82) for the primary sensor table stored at
 *   offset 0x1700 (gid=2680 in sensors.qti). Default slot_mask=0x1f enables
 *   all five verified working sensors (ACCEL, GYRO, MAG, HALL_EFFECT,
 *   PROX_LIGHT).
 * - Returning NOT FOUND for gid=10 (5 zero bytes in sns.reg) avoids an
 *   err_qdi.c:435 user-PD crash in the Invensense ICM gyro driver and lets
 *   gyro probe cleanly.
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/qrtr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct sns_reg_group {
	uint16_t gid;
	uint16_t size;
	uint16_t off;
};

static const struct sns_reg_group sns_reg_groups[] = {
	{ 0, 128, 0x0100 },     { 1040, 16, 0x0200 },   { 2000, 12, 0x0300 },
	{ 2001, 24, 0x0400 },   { 2002, 21, 0x0500 },   { 2500, 234, 0x0600 },
	{ 2600, 24, 0x0700 },   { 2610, 24, 0x0800 },   { 10, 5, 0x0900 },
	{ 50, 3, 0x0a00 },      { 1000, 3, 0x0b00 },    { 1001, 3, 0x0c00 },
	{ 1010, 3, 0x0d00 },    { 1020, 36, 0x0e00 },   { 2620, 24, 0x0f00 },
	{ 2630, 10, 0x1000 },   { 2640, 12, 0x1100 },   { 2050, 172, 0x1200 },
	{ 2650, 52, 0x1300 },   { 65535, 5, 0x1400 },   { 2660, 16, 0x1500 },
	{ 2670, 13, 0x1600 },   { 2680, 256, 0x1700 },  { 2690, 256, 0x1800 },
	{ 2692, 256, 0x1900 },  { 2693, 256, 0x1a00 },  { 2694, 256, 0x1b00 },
	{ 2695, 256, 0x1c00 },  { 2696, 224, 0x1d00 },  { 2700, 224, 0x1e00 },
	{ 2701, 34, 0x1f00 },   { 2800, 4, 0x2000 },    { 2900, 4, 0x2100 },
	{ 2910, 4, 0x2200 },    { 2920, 4, 0x2300 },    { 2930, 36, 0x2400 },
	{ 2940, 8, 0x2500 },    { 2950, 256, 0x2600 },  { 2691, 256, 0x2700 },
	{ 2698, 4, 0x2800 },    { 2960, 143, 0x2900 },  { 2970, 126, 0x2a00 },
	{ 2980, 22, 0x2b00 },   { 2971, 32, 0x2c00 },   { 2990, 256, 0x2d00 },
	{ 2699, 256, 0x2e00 },  { 3000, 256, 0x2f00 },  { 2697, 126, 0x3000 },
	{ 20, 256, 0x3100 },    { 3010, 256, 0x3200 },  { 1050, 256, 0x3300 },
	{ 1090, 256, 0x3400 },  { 1091, 256, 0x3500 },  { 3020, 128, 0x3600 },
	{ 1080, 128, 0x3700 },  { 1081, 3, 0x3800 },    { 1110, 256, 0x3900 },
	{ 3050, 20, 0x3a00 },   { 3040, 256, 0x3b00 },  { 3060, 12, 0x3c00 },
	{ 3070, 24, 0x3d00 },   { 1120, 24, 0x3e00 },   { 1130, 90, 0x3f00 },
	{ 3080, 24, 0x4000 },   { 1140, 24, 0x4100 },   { 1030, 14, 0x4200 },
	{ 3300, 14, 0x4300 },   { 3301, 14, 0x4400 },   { 3302, 14, 0x4500 },
	{ 3303, 14, 0x4600 },   { 3304, 14, 0x4700 },   { 3305, 14, 0x4800 },
	{ 3306, 14, 0x4900 },   { 3307, 14, 0x4a00 },   { 3308, 14, 0x4b00 },
	{ 3309, 14, 0x4c00 },   { 3310, 14, 0x4d00 },   { 3311, 14, 0x4e00 },
	{ 3312, 14, 0x4f00 },   { 3313, 14, 0x5000 },   { 3314, 14, 0x5100 },
	{ 3315, 14, 0x5200 },   { 3316, 14, 0x5300 },   { 3317, 14, 0x5400 },
	{ 3318, 14, 0x5500 },   { 3319, 14, 0x5600 },   { 3320, 14, 0x5700 },
	{ 3321, 14, 0x5800 },   { 3322, 14, 0x5900 },   { 3323, 14, 0x5a00 },
	{ 3324, 14, 0x5b00 },   { 3325, 14, 0x5c00 },   { 3326, 14, 0x5d00 },
	{ 3327, 14, 0x5e00 },   { 3328, 14, 0x5f00 },   { 3329, 20, 0x6000 },
	{ 3090, 28, 0x6100 },   { 3400, 233, 0x6200 },  { 3330, 124, 0x6300 },
};

static uint8_t reg_buf[65536];
static size_t reg_len;

static const struct sns_reg_group *find_group(uint16_t gid)
{
	size_t i;

	for (i = 0; i < sizeof(sns_reg_groups) / sizeof(sns_reg_groups[0]); i++) {
		if (sns_reg_groups[i].gid == gid)
			return &sns_reg_groups[i];
	}
	return NULL;
}

static int advertise(uint32_t service, uint32_t instance, uint32_t version)
{
	struct qrtr_ctrl_pkt pkt = { 0 };
	struct sockaddr_qrtr addr, ns;
	socklen_t slen = sizeof(addr);
	int fd;

	fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}
	if (getsockname(fd, (struct sockaddr *)&addr, &slen) < 0) {
		perror("getsockname");
		close(fd);
		return -1;
	}
	pkt.cmd = QRTR_TYPE_NEW_SERVER;
	pkt.server.service = service;
	pkt.server.instance = version | (instance << 8);
	pkt.server.node = addr.sq_node;
	pkt.server.port = addr.sq_port;

	ns.sq_family = AF_QIPCRTR;
	ns.sq_node = addr.sq_node;
	ns.sq_port = QRTR_PORT_CTRL;
	if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ns, sizeof(ns)) < 0) {
		perror("sendto NEW_SERVER");
		close(fd);
		return -1;
	}
	return fd;
}

static void put_u16(uint8_t *p, uint16_t v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/lib/firmware/qcom/msm8998/fxtec/sns.reg";
	unsigned slot_mask = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 0x1f;
	ssize_t n;
	int rfd, fd;

	rfd = open(path, O_RDONLY);
	if (rfd < 0) {
		perror(path);
		return 1;
	}
	n = read(rfd, reg_buf, sizeof(reg_buf));
	close(rfd);
	if (n <= 0) {
		fprintf(stderr, "sns_reg2d: empty or unreadable %s\n", path);
		return 1;
	}
	reg_len = (size_t)n;

	fd = advertise(271, 0, 2);
	if (fd < 0)
		return 1;
	fprintf(stderr, "sns_reg2d: ready (%zuB from %s, slot_mask=0x%x)\n",
		reg_len, path, slot_mask);

	for (;;) {
		struct sockaddr_qrtr from;
		socklen_t flen = sizeof(from);
		uint8_t req[512], resp[512];
		uint16_t txn, msg, tlv_len;
		size_t off = 7;

		n = recvfrom(fd, req, sizeof(req), 0, (struct sockaddr *)&from, &flen);
		if (n < 7 || req[0] != 0x00)
			continue;

		txn = req[1] | (req[2] << 8);
		msg = req[3] | (req[4] << 8);
		tlv_len = req[5] | (req[6] << 8);

		resp[0] = 0x02; /* QMI_RESPONSE */
		put_u16(resp + 1, txn);
		put_u16(resp + 3, msg);

		if (msg == 0x0004 && tlv_len >= 5 && req[7] == 0x01) {
			uint16_t gid = req[10] | (req[11] << 8);
			const struct sns_reg_group *g = (gid == 10) ? NULL : find_group(gid);

			/* TLV 0x02: sns_common_resp_s_v01 (u8 result, u8 err) */
			resp[off++] = 0x02;
			put_u16(resp + off, 2); off += 2;
			if (g && (size_t)g->off + g->size <= reg_len) {
				uint8_t tmp[256];
				uint16_t sz = g->size;

				resp[off++] = 0; /* SNS_RESULT_SUCCESS_V01 */
				resp[off++] = 0; /* SENSOR1_SUCCESS */
				resp[off++] = 0x03;
				put_u16(resp + off, 2); off += 2;
				put_u16(resp + off, gid); off += 2;

				if (gid == 2690 && (size_t)0x1700 + sz <= reg_len) {
					int k;

					memcpy(tmp, reg_buf + 0x1700, sz);
					for (k = 0; k < 5; k++) {
						if (!(slot_mask & (1u << k)))
							memset(tmp + 0x10 + k * 0x30, 0, 0x30);
					}
				} else {
					memcpy(tmp, reg_buf + g->off, sz);
				}

				if (gid == 2800 && sz < 12) {
					memset(tmp + sz, 0, 12 - sz);
					tmp[10] = 0xff;
					tmp[11] = 0xff;
					sz = 12;
				}
				if (gid == 3329)
					memset(tmp, 0xff, sz);

				resp[off++] = 0x04;
				put_u16(resp + off, 2 + sz); off += 2;
				put_u16(resp + off, sz); off += 2;
				memcpy(resp + off, tmp, sz);
				off += sz;
			} else {
				resp[off++] = 1; /* SNS_RESULT_FAILURE_V01 */
				resp[off++] = 1; /* SENSOR1_EFAILED */
			}
		} else if (msg == 0x0005 && tlv_len >= 5) {
			/* Acknowledge SNS_REG2_GROUP_WRITE_REQ without modifying sns.reg */
			resp[off++] = 0x02;
			put_u16(resp + off, 2); off += 2;
			resp[off++] = 0;
			resp[off++] = 0;
		} else {
			resp[off++] = 0x02;
			put_u16(resp + off, 2); off += 2;
			resp[off++] = 1;
			resp[off++] = 1;
		}
		put_u16(resp + 5, (uint16_t)(off - 7));
		sendto(fd, resp, off, 0, (struct sockaddr *)&from, flen);
	}
	return 0;
}
