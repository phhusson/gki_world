#define _GNU_SOURCE
#include <linux/qrtr.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
static uint16_t le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static void ple16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = v >> 8; }
static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}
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
static void send_qmi(int fd, struct sockaddr_qrtr *dst, uint16_t txn, uint16_t mid, const uint8_t *tlv, uint16_t tl) {
	uint8_t req[256]; req[0] = 0; ple16(req + 1, txn); ple16(req + 3, mid); ple16(req + 5, tl);
	if (tl) memcpy(req + 7, tlv, tl);
	sendto(fd, req, 7 + tl, 0, (struct sockaddr *)dst, sizeof(*dst));
}
static void dump(const char *tag, const uint8_t *buf, ssize_t n, uint64_t t0) {
	if (n < 7) return;
	uint8_t type = buf[0]; uint16_t mid = le16(buf + 3); uint16_t pl = le16(buf + 5);
	if (7 + pl > n) pl = (uint16_t)(n - 7);
	printf("[%7.3f] %s %s mid=0x%04x ", (now_ms() - t0) / 1000.0, tag,
	       type == 4 ? "IND" : (type == 2 ? "RSP" : "MSG"), mid);
	const uint8_t *pay = buf + 7; int o = 0;
	while (o + 3 <= pl) {
		uint8_t t = pay[o]; uint16_t l = le16(pay + o + 1);
		if (o + 3 + l > pl) break;
		printf("t=0x%02x(%u):", t, l);
		for (int k = 0; k < l && k < 16; k++) printf("%02x", pay[o + 3 + k]);
		if (l > 16) printf("..");
		printf(" ");
		o += 3 + l;
	}
	printf("\n");
}
int main(int argc, char **argv) {
	int dur_s = argc > 1 ? atoi(argv[1]) : 25;
	setvbuf(stdout, NULL, _IONBF, 0);
	uint64_t t0 = now_ms();

	int nfd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	int wfd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr ndst = {0}, wdst = {0};
	if (lookup(nfd, 0x03, &ndst) == 0) {
		/* Enable NAS serving sys, sys info, sig info, err rate, rf band */
		uint8_t tlv[] = {
			0x10, 1, 0, 1, /* sys_sel_pref */
			0x15, 1, 0, 1, /* serving_system */
			0x18, 1, 0, 1, /* sys_info */
			0x19, 1, 0, 1, /* sig_info */
			0x1a, 1, 0, 1, /* err_rate */
			0x1b, 1, 0, 1, /* rf_band */
		};
		send_qmi(nfd, &ndst, 1, 0x0003, tlv, sizeof(tlv));
		/* Also request current signal & serving system */
		send_qmi(nfd, &ndst, 2, 0x004f, NULL, 0);
		send_qmi(nfd, &ndst, 3, 0x0024, NULL, 0);
	}
	if (lookup(wfd, 0x01, &wdst) == 0) {
		/* WDS_SET_EVENT_REPORT: channel rate, stats (5s), bearer tech, dormant, data sys status */
		uint8_t tlv[] = {
			0x10, 1, 0, 1, /* channel rate */
			0x11, 5, 0, 1, 0xff, 0x03, 0x00, 0x00, /* transfer stats period=1s */
			0x12, 1, 0, 1, /* data bearer tech */
			0x13, 1, 0, 1, /* dormancy status */
			0x17, 1, 0, 1, /* current data bearer */
			0x19, 1, 0, 1, /* data call status */
		};
		send_qmi(wfd, &wdst, 1, 0x0001, tlv, sizeof(tlv));
		/* Also register for WDS_INDICATION_REGISTER (0x0003): data_sys_status */
		uint8_t r2[] = {
			0x10, 1, 0, 1,
			0x12, 1, 0, 1,
			0x13, 1, 0, 1,
			0x14, 1, 0, 1,
		};
		send_qmi(wfd, &wdst, 2, 0x0003, r2, sizeof(r2));
	}

	struct pollfd pfds[2] = {
		{.fd = nfd, .events = POLLIN},
		{.fd = wfd, .events = POLLIN},
	};
	uint64_t end = t0 + (uint64_t)dur_s * 1000ULL;
	uint8_t buf[2048];
	while (now_ms() < end) {
		int left = (int)(end - now_ms());
		if (left <= 0) break;
		int r = poll(pfds, 2, left > 1000 ? 1000 : left);
		if (r <= 0) continue;
		if (pfds[0].revents & POLLIN) {
			ssize_t n = recv(nfd, buf, sizeof(buf), 0);
			dump("NAS", buf, n, t0);
		}
		if (pfds[1].revents & POLLIN) {
			ssize_t n = recv(wfd, buf, sizeof(buf), 0);
			dump("WDS", buf, n, t0);
		}
	}
	close(nfd);
	close(wfd);
	return 0;
}
