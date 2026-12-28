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
static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t get_le64(const uint8_t *p)
{
	return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}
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

static void dump_tlvs(const char *tag, const uint8_t *pay, uint16_t pay_len)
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
		} else {
			printf("t=0x%02x(%u):", t, l);
			for (uint16_t k = 0; k < l && k < 64; k++) printf("%02x", v[k]);
			if (l > 64) printf("...");
			printf(" ");
		}
		off += 3 + l;
	}
	printf("\n");
}

static int qmi_call(uint32_t svc, uint16_t msg_id, const uint8_t *tlv, uint16_t tlv_len,
		    const char *label, int wait_ind, int timeout_ms)
{
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr dst = {0};
	if (lookup_service(fd, svc, &dst) < 0) {
		printf("[%s] svc 0x%x not found\n", label, svc);
		close(fd);
		return -1;
	}
	uint8_t req[256];
	req[0] = 0x00; put_le16(req + 1, 1); put_le16(req + 3, msg_id); put_le16(req + 5, tlv_len);
	if (tlv_len) memcpy(req + 7, tlv, tlv_len);
	if (sendto(fd, req, 7 + tlv_len, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
		printf("[%s] sendto err %d\n", label, errno);
		close(fd);
		return -1;
	}
	uint8_t buf[4096];
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int got_resp = 0, got_ind = 0;
	for (int i = 0; i < 6; i++) {
		if (poll(&pfd, 1, timeout_ms) <= 0) break;
		struct sockaddr_qrtr from = {0}; socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
		if (n < 7) continue;
		uint8_t type = buf[0];
		uint16_t mid = get_le16(buf + 3);
		uint16_t pay_len = get_le16(buf + 5);
		if (7 + pay_len > n) pay_len = (uint16_t)(n - 7);
		if (type == 0x02 && mid == msg_id) {
			dump_tlvs(label, buf + 7, pay_len);
			got_resp = 1;
			if (!wait_ind) break;
		} else if (type == 0x04 && mid == msg_id) {
			char ilabel[64];
			snprintf(ilabel, sizeof(ilabel), "%s_IND", label);
			dump_tlvs(ilabel, buf + 7, pay_len);
			got_ind = 1;
			if (got_resp) break;
		}
	}
	if (!got_resp) printf("[%s] timeout\n", label);
	if (wait_ind && !got_ind) printf("[%s_IND] timeout\n", label);
	close(fd);
	return got_resp ? 0 : -1;
}

static void list_qrtr(void)
{
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr me = {0}, ctrl = {0}, from = {0};
	struct qrtr_ctrl_pkt pkt = {0};
	socklen_t len = sizeof(me);
	getsockname(fd, (struct sockaddr *)&me, &len);
	ctrl.sq_family = AF_QIPCRTR; ctrl.sq_node = me.sq_node; ctrl.sq_port = QRTR_PORT_CTRL;
	pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
	sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl));
	printf("=== QRTR SERVICES ===\n");
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		if (poll(&pfd, 1, 1000) <= 0) break;
		socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &flen);
		if (n < (ssize_t)sizeof(pkt) || pkt.cmd != QRTR_TYPE_NEW_SERVER) continue;
		if (!pkt.server.service && !pkt.server.node && !pkt.server.port) break;
		printf("  svc=0x%04x inst=%u node=%u port=%u\n",
		       pkt.server.service, pkt.server.instance,
		       pkt.server.node, pkt.server.port);
	}
	close(fd);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	list_qrtr();

	printf("\n=== DMS ===\n");
	qmi_call(0x02, 0x002d, NULL, 0, "DMS_OP_MODE", 0, 2000);
	qmi_call(0x02, 0x0045, NULL, 0, "DMS_BAND_CAP", 0, 2000);
	qmi_call(0x02, 0x0023, NULL, 0, "DMS_REV", 0, 2000);

	printf("\n=== UIM ===\n");
	qmi_call(0x0b, 0x002f, NULL, 0, "UIM_CARD_STATUS", 0, 2000);

	printf("\n=== NAS ===\n");
	qmi_call(0x03, 0x0034, NULL, 0, "NAS_SYS_SEL_PREF", 0, 2000);
	qmi_call(0x03, 0x0031, NULL, 0, "NAS_RF_BAND_INFO", 0, 2000);
	qmi_call(0x03, 0x0043, NULL, 0, "NAS_CELL_LOC_INFO", 0, 2000);
	qmi_call(0x03, 0x0024, NULL, 0, "NAS_SERVING_SYS", 0, 2000);
	qmi_call(0x03, 0x004d, NULL, 0, "NAS_SYS_INFO", 0, 2000);
	qmi_call(0x03, 0x0025, NULL, 0, "NAS_HOME_NET", 0, 2000);
	qmi_call(0x03, 0x0052, NULL, 0, "NAS_OPERATOR_NAME", 0, 2000);

	printf("\n=== PDC ===\n");
	uint8_t pdc_hw[7] = { 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
	uint8_t pdc_sw[7] = { 0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00 };
	qmi_call(0x24, 0x0022, pdc_hw, sizeof(pdc_hw), "PDC_SEL_HW", 1, 2000);
	qmi_call(0x24, 0x0022, pdc_sw, sizeof(pdc_sw), "PDC_SEL_SW", 1, 2000);

	printf("\n=== WDS ===\n");
	uint8_t prof_3gpp[4] = { 0x01, 0x01, 0x00, 0x00 };
	qmi_call(0x01, 0x002a, prof_3gpp, sizeof(prof_3gpp), "WDS_PROF_LIST_3GPP", 0, 2000);

	return 0;
}
