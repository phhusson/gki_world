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

static void dump_tlvs(const char *tag, uint16_t mid, const uint8_t *pay, uint16_t pay_len)
{
	size_t off = 0;
	printf("[%s 0x%04x] ", tag, mid);
	while (off + 3 <= pay_len) {
		uint8_t t = pay[off];
		uint16_t l = get_le16(pay + off + 1);
		if (off + 3 + l > pay_len) break;
		const uint8_t *v = pay + off + 3;
		if (t == 0x02 && l >= 4) {
			printf("res=%u err=%u ", get_le16(v), get_le16(v + 2));
		} else {
			printf("t=0x%02x(%u):", t, l);
			for (uint16_t k = 0; k < l && k < 32; k++) printf("%02x", v[k]);
			if (l > 32) printf("...");
			printf(" ");
		}
		off += 3 + l;
	}
	printf("\n");
}

int main(int argc, char **argv)
{
	uint16_t mcc = (argc > 1) ? (uint16_t)atoi(argv[1]) : 208;
	uint16_t mnc = (argc > 2) ? (uint16_t)atoi(argv[2]) : 1;
	uint8_t rat  = (argc > 3) ? (uint8_t)atoi(argv[3]) : 8;
	int wait_s   = (argc > 4) ? atoi(argv[4]) : 35;

	setvbuf(stdout, NULL, _IONBF, 0);

	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr dst = {0};
	if (lookup_service(fd, 0x03, &dst) < 0) {
		printf("NAS not found\n");
		return 1;
	}

	/* QMI_NAS_INDICATION_REGISTER = 0x0003: enable serving_sys(0x10), sys_info(0x18),
	 * sig_info(0x19), network_reject(0x28)? No, 0x1e=reg_reject_info, 0x1f=managed_roaming,
	 * 0x12=ddtm_events, 0x13=sys_sel_pref, 0x11=sig_str */
	uint8_t reg_tlv[] = {
		0x10, 0x01, 0x00, 0x01, /* serving system */
		0x18, 0x01, 0x00, 0x01, /* sys info */
		0x19, 0x01, 0x00, 0x01, /* sig info */
		0x22, 0x01, 0x00, 0x01, /* network_reject (ind 0x0068) */
	};
	uint8_t req[128];
	uint16_t txn = 1;
	req[0] = 0x00; put_le16(req + 1, txn++); put_le16(req + 3, 0x0003); put_le16(req + 5, sizeof(reg_tlv));
	memcpy(req + 7, reg_tlv, sizeof(reg_tlv));
	sendto(fd, req, 7 + sizeof(reg_tlv), 0, (struct sockaddr *)&dst, sizeof(dst));

	/* Wait briefly for ind_reg response */
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	uint8_t buf[4096];
	if (poll(&pfd, 1, 2000) > 0) {
		struct sockaddr_qrtr from = {0}; socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
		if (n >= 7) dump_tlvs(buf[0] == 4 ? "IND" : "RSP", get_le16(buf + 3), buf + 7, (uint16_t)(n - 7));
	}

	/* Ensure modem is ONLINE (DMS 0x002e, mode=0) */
	{
		int dfd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		struct sockaddr_qrtr ddst = {0};
		if (lookup_service(dfd, 0x02, &ddst) == 0) {
			uint8_t on[4] = { 0x01, 0x01, 0x00, 0x00 };
			req[0] = 0x00; put_le16(req + 1, txn++); put_le16(req + 3, 0x002e); put_le16(req + 5, 4);
			memcpy(req + 7, on, 4);
			sendto(dfd, req, 11, 0, (struct sockaddr *)&ddst, sizeof(ddst));
			struct pollfd dpfd = { .fd = dfd, .events = POLLIN };
			if (poll(&dpfd, 1, 2000) > 0) {
				struct sockaddr_qrtr from = {0}; socklen_t flen = sizeof(from);
				ssize_t n = recvfrom(dfd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
				if (n >= 7) dump_tlvs("DMS_ON", get_le16(buf + 3), buf + 7, (uint16_t)(n - 7));
			}
		}
		close(dfd);
	}
	sleep(1);

	/* Send QMI_NAS_INITIATE_NETWORK_REGISTER (0x0022) */
	uint8_t ntlv[16];
	int off = 0;
	ntlv[off++] = 0x01; put_le16(ntlv + off, 1); off += 2; ntlv[off++] = 0x02;
	ntlv[off++] = 0x10; put_le16(ntlv + off, 5); off += 2;
	put_le16(ntlv + off, mcc); off += 2;
	put_le16(ntlv + off, mnc); off += 2;
	ntlv[off++] = rat;
	printf("Sending INIT_REG %u-%02u rat=%u\n", mcc, mnc, rat);
	req[0] = 0x00; put_le16(req + 1, txn++); put_le16(req + 3, 0x0022); put_le16(req + 5, off);
	memcpy(req + 7, ntlv, off);
	sendto(fd, req, 7 + off, 0, (struct sockaddr *)&dst, sizeof(dst));

	for (int elapsed = 0; elapsed < wait_s * 1000; ) {
		int r = poll(&pfd, 1, 1000);
		if (r <= 0) {
			elapsed += 1000;
			continue;
		}
		struct sockaddr_qrtr from = {0}; socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
		if (n < 7) continue;
		uint16_t mid = get_le16(buf + 3);
		uint16_t pay_len = get_le16(buf + 5);
		if (7 + pay_len > n) pay_len = (uint16_t)(n - 7);
		printf("[+%2ds] ", elapsed / 1000);
		dump_tlvs(buf[0] == 4 ? "IND" : "RSP", mid, buf + 7, pay_len);
	}
	close(fd);
	return 0;
}
