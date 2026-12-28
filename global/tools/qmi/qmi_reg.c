// SPDX-License-Identifier: BSD-3-Clause
#define _GNU_SOURCE
#include <errno.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

static uint16_t get_le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static void put_le16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = v >> 8; }

static int lookup_service(int fd, uint32_t svc, struct sockaddr_qrtr *out)
{
	struct sockaddr_qrtr me = {0}, ctrl = {0}, from = {0};
	struct qrtr_ctrl_pkt pkt = {0};
	socklen_t len = sizeof(me);
	getsockname(fd, (struct sockaddr *)&me, &len);
	ctrl.sq_family = AF_QIPCRTR; ctrl.sq_node = me.sq_node; ctrl.sq_port = QRTR_PORT_CTRL;
	pkt.cmd = QRTR_TYPE_NEW_LOOKUP; pkt.server.service = svc;
	if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) return -1;
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		if (poll(&pfd, 1, 1500) <= 0) return -1;
		socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &flen);
		if (n < (ssize_t)sizeof(pkt) || pkt.cmd != QRTR_TYPE_NEW_SERVER) continue;
		if (pkt.server.service == svc) {
			out->sq_family = AF_QIPCRTR; out->sq_node = pkt.server.node; out->sq_port = pkt.server.port;
			return 0;
		}
		if (!pkt.server.service && !pkt.server.node && !pkt.server.port) return -1;
	}
}

static int qmi_call(uint32_t svc, uint16_t msg_id, const uint8_t *tlv, uint16_t tlv_len,
		    int timeout_ms, const char *label, uint8_t *out_buf, int *out_len)
{
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr dst = {0};
	if (lookup_service(fd, svc, &dst) < 0) {
		printf("[%s] svc 0x%x not found\n", label, svc);
		close(fd); return -1;
	}
	uint8_t req[256];
	req[0] = 0x00; put_le16(req + 1, 1); put_le16(req + 3, msg_id); put_le16(req + 5, tlv_len);
	if (tlv_len) memcpy(req + 7, tlv, tlv_len);
	sendto(fd, req, 7 + tlv_len, 0, (struct sockaddr *)&dst, sizeof(dst));
	uint8_t buf[4096];
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	for (int i = 0; i < 6; i++) {
		if (poll(&pfd, 1, timeout_ms) <= 0) break;
		struct sockaddr_qrtr from = {0}; socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
		if (n < 7 || buf[0] != 0x02 || get_le16(buf + 3) != msg_id) continue;
		uint16_t pay_len = get_le16(buf + 5);
		if (7 + pay_len > n) pay_len = (uint16_t)(n - 7);
		if (out_buf && out_len) { memcpy(out_buf, buf + 7, pay_len); *out_len = pay_len; }
		const uint8_t *pay = buf + 7; size_t off = 0; uint16_t res = 0xffff;
		printf("[%s] ", label);
		while (off + 3 <= pay_len) {
			uint8_t t = pay[off]; uint16_t l = get_le16(pay + off + 1);
			if (off + 3 + l > pay_len) break;
			const uint8_t *v = pay + off + 3;
			if (t == 0x02 && l >= 4) {
				res = get_le16(v);
				printf("res=%u err=%u ", res, get_le16(v + 2));
			} else if (t == 0x12 && svc == 0x03 && msg_id == 0x0024 && l >= 5) {
				printf("plmn=%u-%02u name=\"%.*s\" ", get_le16(v), get_le16(v + 2), v[4], (const char *)(v + 5));
			} else if (t == 0x01 && svc == 0x03 && msg_id == 0x0024 && l >= 6) {
				printf("reg=%u cs=%u ps=%u cap=%u rad=%u ", v[0], v[1], v[2], v[3], v[5]);
			} else if (t == 0x10 && svc == 0x03 && msg_id == 0x0024 && l >= 1) {
				printf("roam=%u ", v[0]);
			} else if (t == 0x11 && svc == 0x03 && msg_id == 0x0024 && l >= 1) {
				printf("data=%u ", v[0]);
			} else {
				printf("t=0x%02x(%u):", t, l);
				for (uint16_t k = 0; k < l && k < 24; k++) printf("%02x", v[k]);
				printf(" ");
			}
			off += 3 + l;
		}
		printf("\n"); close(fd); return (res == 0) ? 0 : -1;
	}
	printf("[%s] timeout\n", label); close(fd); return -1;
}

int main(int argc, char **argv)
{
	uint16_t mcc = (argc > 1) ? (uint16_t)atoi(argv[1]) : 208;
	uint16_t mnc = (argc > 2) ? (uint16_t)atoi(argv[2]) : 1;
	uint8_t rat  = (argc > 3) ? (uint8_t)atoi(argv[3]) : 8;
	uint8_t tlv[16];
	int off = 0;
	uint8_t sbuf[2048];
	int slen = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	printf("Manual register: %u-%02u rat=0x%02x\n", mcc, mnc, rat);

	/* TLV 0x01: action = 0x02 (MANUAL) */
	tlv[off++] = 0x01; put_le16(tlv + off, 1); off += 2;
	tlv[off++] = 0x02;
	/* TLV 0x10: mcc(u16) + mnc(u16) + rat(u8) */
	tlv[off++] = 0x10; put_le16(tlv + off, 5); off += 2;
	put_le16(tlv + off, mcc); off += 2;
	put_le16(tlv + off, mnc); off += 2;
	tlv[off++] = rat;

	qmi_call(0x03, 0x0022, tlv, off, 35000, "NAS_INIT_REG", NULL, NULL);

	for (int t = 0; t < 45; t += 3) {
		printf("--- t=%ds ---\n", t);
		qmi_call(0x03, 0x0024, NULL, 0, 2000, "NAS_SERVING_SYS", sbuf, &slen);
		qmi_call(0x03, 0x004d, NULL, 0, 2000, "NAS_SYS_INFO", NULL, NULL);
		qmi_call(0x03, 0x004f, NULL, 0, 2000, "NAS_SIG_INFO", NULL, NULL);
		qmi_call(0x03, 0x0031, NULL, 0, 2000, "NAS_RF_BAND", NULL, NULL);
		int p = 0, reg = 0;
		while (p + 3 <= slen) {
			uint8_t ty = sbuf[p]; uint16_t l = get_le16(sbuf + p + 1);
			if (p + 3 + l > slen) break;
			if (ty == 0x01 && l >= 1) reg = sbuf[p + 3];
			p += 3 + l;
		}
		if (reg == 1) {
			printf("=== REGISTERED at t=%ds ===\n", t);
			qmi_call(0x03, 0x0043, NULL, 0, 2000, "NAS_CELL_LOC", NULL, NULL);
			break;
		}
		sleep(3);
	}
	return 0;
}
