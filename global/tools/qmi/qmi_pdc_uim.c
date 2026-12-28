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
static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}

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

static void dump_pdc_info(const char *tag, const uint8_t *pay, uint16_t pay_len)
{
	size_t off = 0;
	printf("[%s] ", tag);
	while (off + 3 <= pay_len) {
		uint8_t t = pay[off];
		uint16_t l = get_le16(pay + off + 1);
		if (off + 3 + l > pay_len) break;
		const uint8_t *v = pay + off + 3;
		if (t == 0x02 && l >= 4) {
			printf("res=%u err=%u ", get_le16(v), get_le16(v + 2));
		} else if (t == 0x11 && l >= 1) {
			printf("t=0x11(%u):", l);
			for (uint16_t k = 0; k < l && k < 64; k++) printf("%02x", v[k]);
			if (l > 64) printf("...");
			printf(" ");
		} else if (t == 0x10 && l >= 2) {
			printf("t=0x10:");
			for (uint16_t k = 0; k < l && k < 32; k++) printf("%02x", v[k]);
			printf(" ");
		} else if (t == 0x11 && l == 0) {
		} else {
			printf("t=0x%02x(%u):", t, l);
			for (uint16_t k = 0; k < l && k < 48; k++) {
				if (v[k] >= 32 && v[k] < 127 && l > 8) putchar(v[k]);
				else printf("%02x", v[k]);
			}
			if (l > 48) printf("...");
			printf(" ");
		}
		off += 3 + l;
	}
	printf("\n");
}

static void qmi_call_ind(uint32_t svc, uint16_t msg_id, const uint8_t *tlv, uint16_t tlv_len,
			 const char *label, int wait_ind)
{
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr dst = {0};
	if (lookup_service(fd, svc, &dst) < 0) {
		printf("[%s] svc 0x%x not found\n", label, svc);
		close(fd);
		return;
	}
	uint8_t req[256];
	req[0] = 0x00; put_le16(req + 1, 1); put_le16(req + 3, msg_id); put_le16(req + 5, tlv_len);
	if (tlv_len) memcpy(req + 7, tlv, tlv_len);
	sendto(fd, req, 7 + tlv_len, 0, (struct sockaddr *)&dst, sizeof(dst));
	uint8_t buf[4096];
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int got_resp = 0, got_ind = 0;
	for (int i = 0; i < 6; i++) {
		if (poll(&pfd, 1, 2000) <= 0) break;
		struct sockaddr_qrtr from = {0}; socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
		if (n < 7) continue;
		uint8_t type = buf[0];
		uint16_t mid = get_le16(buf + 3);
		uint16_t pay_len = get_le16(buf + 5);
		if (7 + pay_len > n) pay_len = (uint16_t)(n - 7);
		if (type == 0x02 && mid == msg_id) {
			dump_pdc_info(label, buf + 7, pay_len);
			got_resp = 1;
			if (!wait_ind) break;
		} else if (type == 0x04 && mid == msg_id) {
			char ilabel[64];
			snprintf(ilabel, sizeof(ilabel), "%s_IND", label);
			dump_pdc_info(ilabel, buf + 7, pay_len);
			got_ind = 1;
			if (got_resp) break;
		}
	}
	if (!got_resp) printf("[%s] timeout\n", label);
	if (wait_ind && !got_ind) printf("[%s_IND] timeout\n", label);
	close(fd);
}

static void pdc_get_info(uint32_t ctype, const uint8_t *id, uint8_t idlen, const char *label)
{
	uint8_t tlv[64];
	int off = 0;
	/* QMI_PDC_GET_CONFIG_INFO = 0x0029, TLV 0x01: config_type (u32) + config_id (u8 len + bytes) */
	tlv[off++] = 0x01;
	put_le16(tlv + off, 4 + 1 + idlen); off += 2;
	put_le32(tlv + off, ctype); off += 4;
	tlv[off++] = idlen;
	memcpy(tlv + off, id, idlen); off += idlen;
	qmi_call_ind(0x24, 0x0029, tlv, off, label, 1);
}

static void pdc_list(uint32_t ctype, const char *label)
{
	uint8_t tlv[16];
	int off = 0;
	tlv[off++] = 0x10; put_le16(tlv + off, 4); off += 2; put_le32(tlv + off, 1); off += 4;
	tlv[off++] = 0x11; put_le16(tlv + off, 4); off += 2; put_le32(tlv + off, ctype); off += 4;
	qmi_call_ind(0x24, 0x0026, tlv, off, label, 1);
}

static void uim_read_ef(uint16_t ef_id, const char *label)
{
	/* Session: gw_pri (type=0, aid_len=0) */
	uint8_t tlv[64];
	int off = 0;
	tlv[off++] = 0x01; put_le16(tlv + off, 2); off += 2;
	tlv[off++] = 0x00; tlv[off++] = 0x00;
	/* File ID: ef_id + path 3f00/7fff */
	tlv[off++] = 0x02; put_le16(tlv + off, 7); off += 2;
	put_le16(tlv + off, ef_id); off += 2;
	tlv[off++] = 4;
	tlv[off++] = 0x00; tlv[off++] = 0x3f;
	tlv[off++] = 0xff; tlv[off++] = 0x7f;
	/* Read transparent: offset=0, length=0 (whole file) */
	tlv[off++] = 0x03; put_le16(tlv + off, 4); off += 2;
	put_le16(tlv + off, 0); off += 2;
	put_le16(tlv + off, 0); off += 2;
	qmi_call_ind(0x0b, 0x0020, tlv, off, label, 0);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const uint8_t sw_id[20] = {
		0x7a,0xf5,0x2e,0xaa,0xd0,0x94,0xb6,0x61,0x7f,0xd1,
		0x63,0xca,0x73,0x70,0x86,0x33,0x64,0x60,0x1f,0x22
	};
	printf("=== PDC ===\n");
	pdc_get_info(1, sw_id, 20, "PDC_INFO_SW_ACTIVE");
	pdc_list(0, "PDC_LIST_HW");
	pdc_list(1, "PDC_LIST_SW");

	printf("\n=== UIM EFs ===\n");
	uim_read_ef(0x6f07, "EF_IMSI");
	uim_read_ef(0x6f7b, "EF_FPLMN");
	uim_read_ef(0x6f46, "EF_SPN");
	uim_read_ef(0x6fad, "EF_AD");
	uim_read_ef(0x6f7e, "EF_LOCI");
	uim_read_ef(0x6f73, "EF_PSLOCI");
	uim_read_ef(0x6fe3, "EF_EPSLOCI");
	return 0;
}
