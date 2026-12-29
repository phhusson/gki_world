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

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)(v >> 8);
}

static int lookup_service(int fd, uint32_t svc, struct sockaddr_qrtr *out)
{
	struct sockaddr_qrtr me = {0}, ctrl = {0}, from = {0};
	struct qrtr_ctrl_pkt pkt = {0};
	socklen_t len = sizeof(me);

	getsockname(fd, (struct sockaddr *)&me, &len);
	ctrl.sq_family = AF_QIPCRTR;
	ctrl.sq_node = me.sq_node;
	ctrl.sq_port = QRTR_PORT_CTRL;

	pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
	pkt.server.service = svc;
	if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0)
		return -1;

	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		if (poll(&pfd, 1, 1000) <= 0)
			return -1;
		socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &flen);
		if (n < (ssize_t)sizeof(pkt))
			continue;
		if (pkt.cmd != QRTR_TYPE_NEW_SERVER)
			continue;
		if (pkt.server.service == 0 && pkt.server.instance == 0 &&
		    pkt.server.node == 0 && pkt.server.port == 0)
			return -1;
		if (pkt.server.service == svc) {
			out->sq_family = AF_QIPCRTR;
			out->sq_node = pkt.server.node;
			out->sq_port = pkt.server.port;
			return 0;
		}
	}
}

static int qmi_call(uint32_t svc, uint16_t msg_id, const uint8_t *tlv,
		    uint16_t tlv_len, int timeout_ms, const char *label)
{
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}
	struct sockaddr_qrtr dst = {0};
	if (lookup_service(fd, svc, &dst) < 0) {
		printf("[%s] svc 0x%x not found\n", label, svc);
		close(fd);
		return -1;
	}

	uint8_t req[256];
	req[0] = 0x00;
	put_le16(req + 1, 1);
	put_le16(req + 3, msg_id);
	put_le16(req + 5, tlv_len);
	if (tlv_len)
		memcpy(req + 7, tlv, tlv_len);
	if (sendto(fd, req, 7 + tlv_len, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
		printf("[%s] sendto failed: %s\n", label, strerror(errno));
		close(fd);
		return -1;
	}

	uint8_t buf[4096];
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	for (int i = 0; i < 5; i++) {
		if (poll(&pfd, 1, timeout_ms) <= 0)
			break;
		struct sockaddr_qrtr from = {0};
		socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
		if (n < 7 || buf[0] != 0x02 || get_le16(buf + 3) != msg_id)
			continue;
		uint16_t pay_len = get_le16(buf + 5);
		if (7 + pay_len > n)
			pay_len = (uint16_t)(n - 7);
		const uint8_t *pay = buf + 7;
		size_t off = 0;
		uint16_t res = 0xffff, err = 0xffff;
		printf("[%s] ", label);
		while (off + 3 <= pay_len) {
			uint8_t t = pay[off];
			uint16_t l = get_le16(pay + off + 1);
			if (off + 3 + l > pay_len)
				break;
			const uint8_t *v = pay + off + 3;
			if (t == 0x02 && l >= 4) {
				res = get_le16(v);
				err = get_le16(v + 2);
				printf("res=%u err=%u ", res, err);
			} else if (t == 0x10 && svc == 0x03 && msg_id == 0x0021 && l >= 2) {
				uint16_t cnt = get_le16(v);
				int p = 2;
				printf("networks=%u:\n", cnt);
				for (int k = 0; k < cnt && p + 6 <= l; k++) {
					uint16_t mcc = get_le16(v + p);
					uint16_t mnc = get_le16(v + p + 2);
					uint8_t st = v[p + 4];
					uint8_t dlen = v[p + 5];
					p += 6;
					if (p + dlen > l)
						break;
					printf("  %u-%02u st=0x%02x \"%.*s\"\n", mcc, mnc, st, dlen, (const char *)(v + p));
					p += dlen;
				}
			} else {
				printf("t=0x%02x(len=%u):", t, l);
				for (uint16_t k = 0; k < l && k < 64; k++)
					printf("%02x", v[k]);
				printf(" ");
			}
			off += 3 + l;
		}
		printf("\n");
		close(fd);
		return (res == 0) ? 0 : -1;
	}
	printf("[%s] timeout\n", label);
	close(fd);
	return -1;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	qmi_call(0x0b, 0x002f, NULL, 0, 2000, "UIM_CARD_STATUS");
	qmi_call(0x03, 0x0021, NULL, 0, 120000, "NAS_NETWORK_SCAN");
	return 0;
}
