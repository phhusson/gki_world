#define _GNU_SOURCE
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
static uint16_t le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static int32_t s32(const uint8_t *p) { return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24)); }
static int16_t s16(const uint8_t *p) { return (int16_t)le16(p); }
static void ple16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = v >> 8; }
static int lookup(int fd, uint32_t svc, struct sockaddr_qrtr *out) {
	struct sockaddr_qrtr me = {0}, ctrl = {0}, from = {0};
	struct qrtr_ctrl_pkt pkt = {0};
	socklen_t len = sizeof(me);
	getsockname(fd, (struct sockaddr *)&me, &len);
	ctrl.sq_family = AF_QIPCRTR; ctrl.sq_node = me.sq_node; ctrl.sq_port = QRTR_PORT_CTRL;
	pkt.cmd = QRTR_TYPE_NEW_LOOKUP; pkt.server.service = svc;
	sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl));
	for (;;) {
		struct pollfd pfd = {.fd = fd, .events = POLLIN};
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
static void call(int fd, struct sockaddr_qrtr *dst, uint16_t txn, uint16_t mid, const char *lbl) {
	uint8_t req[7]; req[0] = 0; ple16(req + 1, txn); ple16(req + 3, mid); ple16(req + 5, 0);
	sendto(fd, req, 7, 0, (struct sockaddr *)dst, sizeof(*dst));
	uint8_t buf[2048]; struct pollfd pfd = {.fd = fd, .events = POLLIN};
	for (int i = 0; i < 8; i++) {
		if (poll(&pfd, 1, 1500) <= 0) break;
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		if (n < 7 || buf[0] != 0x02 || le16(buf + 3) != mid) continue;
		uint16_t pl = le16(buf + 5); if (7 + pl > n) pl = (uint16_t)(n - 7);
		const uint8_t *pay = buf + 7; int o = 0;
		printf("[%s] ", lbl);
		while (o + 3 <= pl) {
			uint8_t t = pay[o]; uint16_t l = le16(pay + o + 1);
			if (o + 3 + l > pl) break;
			const uint8_t *v = pay + o + 3;
			if (t == 0x02 && l >= 4) printf("res=%u err=%u ", le16(v), le16(v + 2));
			else if (mid == 0x004f && t == 0x14 && l >= 6)
				printf("LTE(rssi=%d rsrq=%d rsrp=%d snr=%.1f) ", (int8_t)v[0], (int8_t)v[1], s16(v + 2), s16(v + 4) / 10.0);
			else if (mid == 0x0031 && t == 0x01 && l >= 1) {
				int cnt = v[0]; printf("bands(%d):", cnt);
				for (int k = 0; k < cnt && 1 + (k + 1) * 5 <= l; k++) {
					const uint8_t *e = v + 1 + k * 5;
					printf("[if=%u band=%u ch=%u]", e[0], le16(e + 1), le16(e + 3));
				}
				printf(" ");
			} else if (mid == 0x0024 && t == 0x01 && l >= 6)
				printf("reg=%u cs=%u ps=%u cap=%u n=%u rat=%u ", v[0], v[1], v[2], v[3], v[4], v[5]);
			else if (mid == 0x0024 && t == 0x12 && l >= 5) {
				int dl = v[4];
				printf("plmn=%u-%u '%.*s' ", le16(v), le16(v + 2), dl, (const char *)(v + 5));
			} else if (mid == 0x0024 && t == 0x15 && l >= 3)
				printf("roam=%u ", v[0]);
			else if (mid == 0x004d && t == 0x13 && l >= 3)
				printf("lte_srv=%u/%u/%u ", v[0], v[1], v[2]);
			else if (mid == 0x004d && t == 0x1e && l >= 8)
				printf("cell_id=0x%x ", s32(v + 4));
			o += 3 + l;
		}
		printf("\n");
		return;
	}
	printf("[%s] timeout\n", lbl);
}
int main(void) {
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr dst = {0};
	if (lookup(fd, 0x03, &dst) != 0) { fprintf(stderr, "NAS lookup failed\n"); return 1; }
	call(fd, &dst, 1, 0x0024, "SERVING_SYS");
	call(fd, &dst, 2, 0x004f, "SIG_INFO");
	call(fd, &dst, 3, 0x0031, "RF_BAND");
	call(fd, &dst, 4, 0x004d, "SYS_INFO");
	close(fd);
	return 0;
}
