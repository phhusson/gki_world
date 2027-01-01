// SPDX-License-Identifier: GPL-2.0-only
/*
 * gkiw-gnss-xtra-raw - zero-dependency QMI_LOC UTC time + XTRA3 injector
 * over raw AF_QIPCRTR (no libqmi/glib needed).
 *
 * Usage:
 *   gkiw-gnss-xtra-raw validity
 *   gkiw-gnss-xtra-raw time
 *   gkiw-gnss-xtra-raw inject <xtra-file>
 *   gkiw-gnss-xtra-raw nmea [seconds]
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/qrtr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define QMI_LOC_SVC		0x0010
#define MSG_REG_EVENTS		0x0021
#define MSG_START		0x0022
#define MSG_STOP		0x0023
#define IND_POS_REPORT		0x0024
#define IND_SV_INFO		0x0025
#define IND_NMEA		0x0026
#define IND_ENGINE_STATE	0x002c
#define MSG_GET_XTRA_SOURCE	0x0036
#define MSG_GET_XTRA_VALIDITY	0x0037
#define MSG_INJECT_UTC_TIME	0x0038
#define MSG_INJECT_XTRA		0x00a7

static void put_u16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put_u32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put_u64(uint8_t *p, uint64_t v) { put_u32(p, v); put_u32(p + 4, v >> 32); }
static uint16_t get_u16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t get_u32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t get_u64(const uint8_t *p) {
	return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}
static float get_f32(const uint8_t *p) { float f; memcpy(&f, p, 4); return f; }

static int tlv_add(uint8_t *buf, int off, uint8_t type, const void *data, uint16_t len)
{
	buf[off] = type;
	put_u16(buf + off + 1, len);
	if (len)
		memcpy(buf + off + 3, data, len);
	return off + 3 + len;
}

static int qmi_send(int fd, const struct sockaddr_qrtr *dst, uint16_t txn,
		    uint16_t msg_id, const uint8_t *tlvs, uint16_t tlv_len)
{
	uint8_t pkt[2048];
	pkt[0] = 0x00;
	put_u16(pkt + 1, txn);
	put_u16(pkt + 3, msg_id);
	put_u16(pkt + 5, tlv_len);
	if (tlv_len)
		memcpy(pkt + 7, tlvs, tlv_len);
	return sendto(fd, pkt, 7 + tlv_len, 0, (const struct sockaddr *)dst, sizeof(*dst));
}

static int find_loc(int fd, struct sockaddr_qrtr *out)
{
	struct sockaddr_qrtr sq = { .sq_family = AF_QIPCRTR, .sq_node = 0, .sq_port = 0 };
	socklen_t sl = sizeof(sq);
	if (getsockname(fd, (struct sockaddr *)&sq, &sl) < 0)
		return -1;
	sq.sq_port = QRTR_PORT_CTRL;
	struct qrtr_ctrl_pkt pkt = { .cmd = QRTR_TYPE_NEW_LOOKUP };
	pkt.server.service = QMI_LOC_SVC;
	if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&sq, sizeof(sq)) < 0)
		return -1;
	struct timeval tv = { .tv_sec = 3 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	for (;;) {
		struct qrtr_ctrl_pkt rp;
		if (recv(fd, &rp, sizeof(rp), 0) <= 0)
			return -1;
		if (rp.cmd == QRTR_TYPE_NEW_SERVER && rp.server.service == QMI_LOC_SVC) {
			out->sq_family = AF_QIPCRTR;
			out->sq_node = rp.server.node;
			out->sq_port = rp.server.port;
			return 0;
		}
	}
}

static int parse_result(const uint8_t *p, uint16_t len, uint16_t *err_out)
{
	for (uint16_t off = 0; off + 3 <= len; ) {
		uint8_t t = p[off];
		uint16_t l = get_u16(p + off + 1);
		off += 3;
		if (off + l > len)
			break;
		if (t == 0x02 && l == 4) {
			*err_out = get_u16(p + off + 2);
			return get_u16(p + off);
		}
		off += l;
	}
	return -1;
}

static int wait_resp_ind(int fd, uint16_t msg_id, int want_ind, uint32_t *ind_status,
			 uint8_t *ind_buf, uint16_t *ind_len)
{
	uint8_t buf[2048];
	int got_resp = 0, got_ind = !want_ind;
	uint16_t err = 0;
	for (int tries = 0; tries < 20 && (!got_resp || !got_ind); tries++) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		if (n < 7)
			return -1;
		uint8_t flags = buf[0];
		uint16_t mid = get_u16(buf + 3);
		uint16_t len = get_u16(buf + 5);
		if (7 + len > n)
			continue;
		if (flags == 0x02 && mid == msg_id) {
			int r = parse_result(buf + 7, len, &err);
			if (r != 0) {
				fprintf(stderr, "qmi 0x%04x err: res=%d err=0x%04x\n", msg_id, r, err);
				return -2;
			}
			got_resp = 1;
		} else if (flags == 0x04 && mid == msg_id) {
			uint32_t st = 999;
			for (uint16_t off = 0; off + 3 <= len; ) {
				uint8_t t = buf[7 + off];
				uint16_t l = get_u16(buf + 7 + off + 1);
				off += 3;
				if (off + l > len)
					break;
				if (t == 0x01 && l == 4)
					st = get_u32(buf + 7 + off);
				off += l;
			}
			if (ind_status)
				*ind_status = st;
			if (ind_buf && ind_len) {
				memcpy(ind_buf, buf + 7, len);
				*ind_len = len;
			}
			got_ind = 1;
		}
	}
	return (got_resp && got_ind) ? 0 : -1;
}

static int cmd_validity(int fd, const struct sockaddr_qrtr *loc, uint16_t *txn)
{
	uint8_t ind[256];
	uint16_t ilen = 0;
	uint32_t ist = 999;
	qmi_send(fd, loc, (*txn)++, MSG_GET_XTRA_VALIDITY, NULL, 0);
	if (wait_resp_ind(fd, MSG_GET_XTRA_VALIDITY, 1, &ist, ind, &ilen) != 0)
		return 1;
	for (uint16_t off = 0; off + 3 <= ilen; ) {
		uint8_t t = ind[off];
		uint16_t l = get_u16(ind + off + 1);
		off += 3;
		if (off + l > ilen)
			break;
		if (t == 0x10 && l >= 10) {
			uint64_t start_utc = get_u64(ind + off);
			uint16_t dur_h = get_u16(ind + off + 8);
			time_t ts = (time_t)start_utc;
			struct tm *tm = gmtime(&ts);
			char tbuf[32];
			strftime(tbuf, sizeof(tbuf), "%Y-%m-%dT%H:%M:%SZ", tm);
			printf("status=%u start=%s duration=%uh\n", ist, tbuf, dur_h);
			return (ist == 0 && dur_h > 0) ? 0 : 1;
		}
		off += l;
	}
	return 1;
}

static int cmd_time(int fd, const struct sockaddr_qrtr *loc, uint16_t *txn)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	uint64_t utc_ms = (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
	uint32_t unc_ms = 5000;
	uint8_t tlvs[32], tmp[8];
	int tlen = 0;
	put_u64(tmp, utc_ms);
	tlen = tlv_add(tlvs, tlen, 0x01, tmp, 8);
	put_u32(tmp, unc_ms);
	tlen = tlv_add(tlvs, tlen, 0x02, tmp, 4);
	uint32_t ist = 999;
	qmi_send(fd, loc, (*txn)++, MSG_INJECT_UTC_TIME, tlvs, tlen);
	if (wait_resp_ind(fd, MSG_INJECT_UTC_TIME, 1, &ist, NULL, NULL) != 0 || ist != 0) {
		fprintf(stderr, "time inject failed: status=%u\n", ist);
		return 1;
	}
	printf("time injected: %llu ms\n", (unsigned long long)utc_ms);
	return 0;
}

static int cmd_inject(int fd, const struct sockaddr_qrtr *loc, uint16_t *txn, const char *path)
{
	int xfd = open(path, O_RDONLY);
	if (xfd < 0) {
		perror(path);
		return 1;
	}
	struct stat st;
	if (fstat(xfd, &st) < 0 || st.st_size < 1024 || st.st_size > 131072) {
		close(xfd);
		fprintf(stderr, "invalid XTRA file size\n");
		return 1;
	}
	uint8_t *xbuf = malloc(st.st_size);
	if (!xbuf) {
		close(xfd);
		return 1;
	}
	ssize_t xr = read(xfd, xbuf, st.st_size);
	close(xfd);
	if (xr != st.st_size) {
		free(xbuf);
		return 1;
	}
	uint32_t total_size = (uint32_t)st.st_size;
	uint16_t chunk = 1024;
	uint16_t total_parts = (total_size + chunk - 1) / chunk;
	uint8_t tlvs[1500], pdata[2 + 1024], tmp[8];

	for (uint16_t p = 1; p <= total_parts; p++) {
		uint32_t off = (uint32_t)(p - 1) * chunk;
		uint16_t plen = (off + chunk <= total_size) ? chunk : (uint16_t)(total_size - off);
		int tlen = 0;
		put_u32(tmp, total_size);
		tlen = tlv_add(tlvs, tlen, 0x01, tmp, 4);
		put_u16(tmp, total_parts);
		tlen = tlv_add(tlvs, tlen, 0x02, tmp, 2);
		put_u16(tmp, p);
		tlen = tlv_add(tlvs, tlen, 0x03, tmp, 2);
		put_u16(pdata, plen);
		memcpy(pdata + 2, xbuf + off, plen);
		tlen = tlv_add(tlvs, tlen, 0x04, pdata, 2 + plen);
		uint32_t ist = 999;
		qmi_send(fd, loc, (*txn)++, MSG_INJECT_XTRA, tlvs, tlen);
		if (wait_resp_ind(fd, MSG_INJECT_XTRA, 1, &ist, NULL, NULL) != 0 || ist != 0) {
			fprintf(stderr, "XTRA part %u/%u failed (status=%u)\n", p, total_parts, ist);
			free(xbuf);
			return 1;
		}
	}
	free(xbuf);
	printf("injected %u bytes (%u parts)\n", total_size, total_parts);
	return 0;
}

static int cmd_nmea(int fd, const struct sockaddr_qrtr *loc, uint16_t *txn, int secs)
{
	uint8_t tlvs[64], tmp[8];
	put_u64(tmp, 0x87ULL);
	int tlen = tlv_add(tlvs, 0, 0x01, tmp, 8);
	qmi_send(fd, loc, (*txn)++, MSG_REG_EVENTS, tlvs, tlen);

	tlen = 0;
	tmp[0] = 1;
	tlen = tlv_add(tlvs, tlen, 0x01, tmp, 1);
	put_u32(tmp, 1);
	tlen = tlv_add(tlvs, tlen, 0x10, tmp, 4);
	put_u32(tmp, 1);
	tlen = tlv_add(tlvs, tlen, 0x12, tmp, 4);
	put_u32(tmp, 1000);
	tlen = tlv_add(tlvs, tlen, 0x13, tmp, 4);
	qmi_send(fd, loc, (*txn)++, MSG_START, tlvs, tlen);

	struct timeval tv = { .tv_sec = 1 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	time_t end = time(NULL) + secs;
	uint8_t buf[2048];
	int nmea_cnt = 0, sv_cnt = 0, pos_cnt = 0;
	while (time(NULL) < end) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		if (n < 7)
			continue;
		if (buf[0] != 0x04)
			continue;
		uint16_t mid = get_u16(buf + 3);
		uint16_t len = get_u16(buf + 5);
		if (7 + len > n)
			continue;
		const uint8_t *p = buf + 7;
		if (mid == IND_NMEA) {
			for (uint16_t off = 0; off + 3 <= len; ) {
				uint8_t t = p[off];
				uint16_t l = get_u16(p + off + 1);
				off += 3;
				if (off + l > len) break;
				if (t == 0x01) {
					nmea_cnt++;
					fwrite(p + off, 1, l, stdout);
					if (l && p[off + l - 1] != '\n') putchar('\n');
					fflush(stdout);
				}
				off += l;
			}
		} else if (mid == IND_SV_INFO) {
			sv_cnt++;
			for (uint16_t off = 0; off + 3 <= len; ) {
				uint8_t t = p[off];
				uint16_t l = get_u16(p + off + 1);
				off += 3;
				if (off + l > len) break;
				if (t == 0x10 && l >= 1) {
					uint8_t cnt = p[off];
					int pos = off + 1, heard = 0;
					float best = 0;
					for (int i = 0; i < cnt && pos + 21 <= off + l; i++, pos += 21) {
						float snr = get_f32(p + pos + 17);
						if (snr > 0) { heard++; if (snr > best) best = snr; }
					}
					printf("[SV] total=%u heard=%d best_cn0=%.1f\n", cnt, heard, best);
					fflush(stdout);
				}
				off += l;
			}
		} else if (mid == IND_POS_REPORT) {
			pos_cnt++;
		} else if (mid == IND_ENGINE_STATE) {
			for (uint16_t off = 0; off + 3 <= len; ) {
				uint8_t t = p[off];
				uint16_t l = get_u16(p + off + 1);
				off += 3;
				if (off + l > len) break;
				if (t == 0x01 && l == 4)
					printf("[ENG] state=%u\n", get_u32(p + off));
				off += l;
			}
		}
	}
	tmp[0] = 1;
	tlen = tlv_add(tlvs, 0, 0x01, tmp, 1);
	qmi_send(fd, loc, (*txn)++, MSG_STOP, tlvs, tlen);
	printf("[SUMMARY] nmea=%d sv=%d pos=%d\n", nmea_cnt, sv_cnt, pos_cnt);
	return (nmea_cnt > 0 || sv_cnt > 0 || pos_cnt > 0) ? 0 : 1;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s validity|time|inject <file>|nmea [secs]\n", argv[0]);
		return 2;
	}
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("AF_QIPCRTR");
		return 1;
	}
	struct sockaddr_qrtr loc = { 0 };
	if (find_loc(fd, &loc) < 0) {
		fprintf(stderr, "QMI_LOC not found\n");
		close(fd);
		return 1;
	}
	uint16_t txn = 1;
	int rc = 1;
	if (!strcmp(argv[1], "validity"))
		rc = cmd_validity(fd, &loc, &txn);
	else if (!strcmp(argv[1], "time"))
		rc = cmd_time(fd, &loc, &txn);
	else if (!strcmp(argv[1], "inject") && argc >= 3)
		rc = cmd_inject(fd, &loc, &txn, argv[2]);
	else if (!strcmp(argv[1], "nmea"))
		rc = cmd_nmea(fd, &loc, &txn, argc >= 3 ? atoi(argv[2]) : 10);
	close(fd);
	return rc;
}
