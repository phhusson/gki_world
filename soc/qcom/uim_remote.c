// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Qualcomm QMI_UIM_REMOTE (service 0x32) <-> vpcd TCP bridge.
 *
 * Usage:
 *   uim_remote --probe                    Lookup 0x32, query supported msgs, send RESET.
 *   uim_remote --test-event [slot]        Send CONNECTION_AVAILABLE (0x0021) and log INDs.
 *   uim_remote --vpcd <ip> <port> [slot]  Bridge QMI_UIM_REMOTE <-> vpcd TCP server.
 *
 * vpcd wire format (TCP):
 *   Each frame is [u16 big-endian len][payload bytes].
 *   Control frames (len == 1, sent by client):
 *     0x00 = power off
 *     0x01 = power on
 *     0x02 = reset
 *     0x04 = get ATR (server replies with [u16 len][ATR])
 *   Any other frame is a raw ISO 7816 C-APDU; server replies with [u16 len][R-APDU].
 */

#include <arpa/inet.h>
#include <errno.h>
#include <linux/qrtr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define QMI_UIM_REMOTE_SVC_ID		0x32

#define QMI_TYPE_REQ			0x00
#define QMI_TYPE_RESP			0x02
#define QMI_TYPE_IND			0x04

#define QMI_MSG_GET_SUPPORTED_MSGS	0x001E
#define QMI_UIM_REMOTE_RESET_REQ	0x0020
#define QMI_UIM_REMOTE_EVENT_REQ	0x0021
#define QMI_UIM_REMOTE_APDU_REQ		0x0022

#define QMI_UIM_REMOTE_CONNECT_IND	0x0023
#define QMI_UIM_REMOTE_DISCONNECT_IND	0x0024
#define QMI_UIM_REMOTE_POWER_UP_IND	0x0025
#define QMI_UIM_REMOTE_POWER_DOWN_IND	0x0026
#define QMI_UIM_REMOTE_RESET_IND	0x0027
#define QMI_UIM_REMOTE_APDU_IND		0x0022

enum uim_remote_event {
	UIM_REMOTE_CONN_UNAVAILABLE = 0,
	UIM_REMOTE_CONN_AVAILABLE   = 1,
	UIM_REMOTE_CARD_INSERTED    = 2,
	UIM_REMOTE_CARD_REMOVED     = 3,
	UIM_REMOTE_CARD_ERROR       = 4,
	UIM_REMOTE_CARD_RESET       = 5,
	UIM_REMOTE_CARD_WAKEUP      = 6,
};

#define VPCD_CTRL_OFF			0x00
#define VPCD_CTRL_ON			0x01
#define VPCD_CTRL_RESET			0x02
#define VPCD_CTRL_ATR			0x04

static uint16_t g_txn;

static void hexdump(const char *tag, const uint8_t *buf, size_t len)
{
	printf("%s (%zu B):", tag, len);
	for (size_t i = 0; i < len; i++) {
		if (i % 16 == 0)
			printf("\n  %04zx: ", i);
		printf("%02x ", buf[i]);
	}
	printf("\n");
}

static int qrtr_open(struct sockaddr_qrtr *me)
{
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket(AF_QIPCRTR)");
		return -1;
	}
	memset(me, 0, sizeof(*me));
	me->sq_family = AF_QIPCRTR;
	socklen_t sl = sizeof(*me);
	if (getsockname(fd, (struct sockaddr *)me, &sl) < 0) {
		perror("getsockname(AF_QIPCRTR)");
		close(fd);
		return -1;
	}
	return fd;
}

static int qrtr_lookup_svc(int fd, const struct sockaddr_qrtr *me,
			   uint32_t svc_id, struct sockaddr_qrtr *out)
{
	struct sockaddr_qrtr ns = {
		.sq_family = AF_QIPCRTR,
		.sq_node = me->sq_node,
		.sq_port = QRTR_PORT_CTRL,
	};
	struct qrtr_ctrl_pkt pkt = {
		.cmd = QRTR_TYPE_NEW_LOOKUP,
		.server.service = svc_id,
	};
	if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ns, sizeof(ns)) < 0) {
		perror("sendto(lookup)");
		return -1;
	}
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	int found = 0;
	for (;;) {
		struct qrtr_ctrl_pkt r;
		ssize_t n = recv(fd, &r, sizeof(r), 0);
		if (n < (ssize_t)sizeof(r))
			break;
		if (r.cmd == QRTR_TYPE_NEW_SERVER && r.server.service == svc_id) {
			memset(out, 0, sizeof(*out));
			out->sq_family = AF_QIPCRTR;
			out->sq_node = r.server.node;
			out->sq_port = r.server.port;
			found = 1;
		} else if (r.cmd == QRTR_TYPE_NEW_SERVER && r.server.service == 0 &&
			   r.server.node == 0 && r.server.port == 0) {
			break;
		}
	}
	return found ? 0 : -1;
}

static int qmi_send(int fd, const struct sockaddr_qrtr *dst,
		    uint16_t msg_id, const uint8_t *tlvs, size_t tlv_len)
{
	uint8_t pkt[2048];
	if (7 + tlv_len > sizeof(pkt))
		return -1;
	uint16_t txn = ++g_txn;
	pkt[0] = QMI_TYPE_REQ;
	pkt[1] = txn & 0xff;
	pkt[2] = txn >> 8;
	pkt[3] = msg_id & 0xff;
	pkt[4] = msg_id >> 8;
	pkt[5] = tlv_len & 0xff;
	pkt[6] = tlv_len >> 8;
	if (tlv_len)
		memcpy(pkt + 7, tlvs, tlv_len);
	return sendto(fd, pkt, 7 + tlv_len, 0, (const struct sockaddr *)dst, sizeof(*dst));
}

static int qmi_send_event(int fd, const struct sockaddr_qrtr *svc,
			  uint32_t event, uint32_t slot,
			  const uint8_t *atr, size_t atr_len)
{
	uint8_t tlvs[512];
	size_t off = 0;

	/* TLV 0x01: event_info { u32 event; u32 slot; } */
	tlvs[off++] = 0x01;
	tlvs[off++] = 0x08;
	tlvs[off++] = 0x00;
	memcpy(tlvs + off, &event, 4); off += 4;
	memcpy(tlvs + off, &slot, 4);  off += 4;

	/* TLV 0x10: optional ATR (u8 len + bytes; max 32 bytes in QMI IDL) */
	if (atr && atr_len > 0 && atr_len <= 32 && off + 4 + atr_len <= sizeof(tlvs)) {
		uint16_t tl = (uint16_t)(1 + atr_len);
		tlvs[off++] = 0x10;
		tlvs[off++] = tl & 0xff;
		tlvs[off++] = tl >> 8;
		tlvs[off++] = (uint8_t)atr_len;
		memcpy(tlvs + off, atr, atr_len);
		off += atr_len;
	}
	return qmi_send(fd, svc, QMI_UIM_REMOTE_EVENT_REQ, tlvs, off);
}

static int qmi_send_apdu_rsp(int fd, const struct sockaddr_qrtr *svc,
			     uint32_t slot, uint32_t status, uint32_t apdu_id,
			     const uint8_t *rsp, size_t rsp_len)
{
	uint8_t tlvs[2048];
	size_t off = 0;

	/* TLV 0x01: u16 apdu_status (0=OK, 1=FAIL) -> { 0x00, 0x00 } */
	tlvs[off++] = 0x01;
	tlvs[off++] = 0x02;
	tlvs[off++] = 0x00;
	tlvs[off++] = (uint8_t)status;
	tlvs[off++] = 0x00;

	/* TLV 0x02: u32 slot (confirmed live: matches APDU_IND TLV 0x01) */
	tlvs[off++] = 0x02;
	tlvs[off++] = 0x04;
	tlvs[off++] = 0x00;
	memcpy(tlvs + off, &slot, 4); off += 4;

	/* TLV 0x03: u32 apdu_id (confirmed live: matches APDU_IND TLV 0x02) */
	tlvs[off++] = 0x03;
	tlvs[off++] = 0x04;
	tlvs[off++] = 0x00;
	memcpy(tlvs + off, &apdu_id, 4); off += 4;

	if (rsp && rsp_len > 0 && off + 11 + 5 + rsp_len <= sizeof(tlvs)) {
		uint32_t total = (uint32_t)rsp_len;
		uint32_t offset = 0;
		uint16_t tl = (uint16_t)(2 + rsp_len);
		uint16_t rl = (uint16_t)rsp_len;

		/* TLV 0x10: response_apdu_info { u32 total_size; u32 offset; } */
		tlvs[off++] = 0x10;
		tlvs[off++] = 0x08;
		tlvs[off++] = 0x00;
		memcpy(tlvs + off, &total, 4);  off += 4;
		memcpy(tlvs + off, &offset, 4); off += 4;

		/* TLV 0x11: response_apdu_segment (u16 len + bytes) */
		tlvs[off++] = 0x11;
		tlvs[off++] = tl & 0xff;
		tlvs[off++] = tl >> 8;
		tlvs[off++] = rl & 0xff;
		tlvs[off++] = rl >> 8;
		memcpy(tlvs + off, rsp, rsp_len);
		off += rsp_len;
	}
	return qmi_send(fd, svc, QMI_UIM_REMOTE_APDU_REQ, tlvs, off);
}

static ssize_t qmi_recv(int fd, struct sockaddr_qrtr *src, uint8_t *buf, size_t cap, int wait_ms)
{
	struct timeval tv = {
		.tv_sec = wait_ms / 1000,
		.tv_usec = (wait_ms % 1000) * 1000,
	};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	for (;;) {
		socklen_t sl = sizeof(*src);
		ssize_t n = recvfrom(fd, buf, cap, 0, (struct sockaddr *)src, &sl);
		if (n < 0)
			return -1;
		if (src->sq_port == QRTR_PORT_CTRL)
			continue;
		return n;
	}
}

static int qmi_recv_dump(int fd, const char *label, int wait_ms)
{
	uint8_t buf[2048];
	struct sockaddr_qrtr src;
	ssize_t n = qmi_recv(fd, &src, buf, sizeof(buf), wait_ms);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			printf("%s: timeout (%d ms)\n", label, wait_ms);
		else
			perror(label);
		return -1;
	}
	if (n >= 7) {
		uint8_t type = buf[0];
		uint16_t txn = buf[1] | (buf[2] << 8);
		uint16_t mid = buf[3] | (buf[4] << 8);
		uint16_t plen = buf[5] | (buf[6] << 8);
		printf("%s: from node=%u port=%u type=0x%02x txn=%u msg=0x%04x len=%u\n",
		       label, src.sq_node, src.sq_port, type, txn, mid, plen);
		hexdump("  payload", buf + 7, (size_t)(n - 7));
		if (mid == QMI_MSG_GET_SUPPORTED_MSGS && n >= 14) {
			size_t off = 7;
			while (off + 3 <= (size_t)n) {
				uint8_t t = buf[off];
				uint16_t l = buf[off + 1] | (buf[off + 2] << 8);
				off += 3;
				if (off + l > (size_t)n)
					break;
				if (t == 0x10 && l >= 2) {
					uint16_t nbits = buf[off] | (buf[off + 1] << 8);
					printf("  supported msgs (%u bits):", nbits);
					for (uint16_t b = 0; b < nbits && (2 + b / 8) < l; b++) {
						if (buf[off + 2 + b / 8] & (1 << (b % 8)))
							printf(" 0x%04x", b);
					}
					printf("\n");
				}
				off += l;
			}
		}
	} else {
		hexdump(label, buf, (size_t)n);
	}
	return (int)n;
}

static int read_all(int fd, uint8_t *buf, size_t len)
{
	size_t got = 0;
	while (got < len) {
		ssize_t n = recv(fd, buf + got, len - got, 0);
		if (n <= 0)
			return -1;
		got += (size_t)n;
	}
	return 0;
}

static int write_all(int fd, const uint8_t *buf, size_t len)
{
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = send(fd, buf + sent, len - sent, 0);
		if (n <= 0)
			return -1;
		sent += (size_t)n;
	}
	return 0;
}

static int vpcd_connect(const char *ip, int port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket(AF_INET)");
		return -1;
	}
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_port = htons((uint16_t)port),
	};
	if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
		fprintf(stderr, "invalid IP: %s\n", ip);
		close(fd);
		return -1;
	}
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("connect(vpcd)");
		close(fd);
		return -1;
	}
	return fd;
}

static int vpcd_send_ctrl(int fd, uint8_t cmd)
{
	uint8_t frame[3] = { 0x00, 0x01, cmd };
	return write_all(fd, frame, sizeof(frame));
}

static int vpcd_transact(int fd, const uint8_t *tx, size_t tx_len,
			 uint8_t *rx, size_t rx_cap)
{
	uint8_t hdr[2] = { (uint8_t)(tx_len >> 8), (uint8_t)(tx_len & 0xff) };
	if (write_all(fd, hdr, 2) < 0 || write_all(fd, tx, tx_len) < 0)
		return -1;
	if (read_all(fd, hdr, 2) < 0)
		return -1;
	size_t rlen = ((size_t)hdr[0] << 8) | hdr[1];
	if (rlen > rx_cap)
		return -1;
	if (rlen && read_all(fd, rx, rlen) < 0)
		return -1;
	return (int)rlen;
}

static int run_vpcd_bridge(int qfd, const struct sockaddr_qrtr *svc,
			   const char *ip, int port, uint32_t slot)
{
	int vfd = vpcd_connect(ip, port);
	if (vfd < 0)
		return 1;
	printf("connected to vpcd server %s:%d (slot=%u)\n", ip, port, slot);

	/* Fetch initial ATR from vpcd server. */
	uint8_t atr[256];
	uint8_t ctrl_atr = VPCD_CTRL_ATR;
	if (vpcd_send_ctrl(vfd, VPCD_CTRL_ON) < 0) {
		perror("vpcd power on");
		close(vfd);
		return 1;
	}
	int atr_len = vpcd_transact(vfd, &ctrl_atr, 1, atr, sizeof(atr));
	if (atr_len < 0) {
		fprintf(stderr, "vpcd get ATR failed\n");
		close(vfd);
		return 1;
	}
	hexdump("vpcd ATR", atr, (size_t)atr_len);

	qmi_send_event(qfd, svc, UIM_REMOTE_CONN_AVAILABLE, slot, NULL, 0);

	uint8_t buf[2048];
	uint8_t rsp[2048];
	for (;;) {
		struct sockaddr_qrtr src;
		ssize_t n = qmi_recv(qfd, &src, buf, sizeof(buf), 60000);
		if (n < 7)
			continue;
		uint8_t type = buf[0];
		uint16_t mid = buf[3] | (buf[4] << 8);
		if (type == QMI_TYPE_RESP) {
			uint16_t res = 0, err = 0;
			if (n >= 14 && buf[7] == 0x02 && buf[8] == 4 && buf[9] == 0) {
				res = buf[10] | (buf[11] << 8);
				err = buf[12] | (buf[13] << 8);
			}
			printf("resp msg=0x%04x len=%zd res=0x%04x err=0x%04x\n",
			       mid, n - 7, res, err);
			continue;
		}
		if (type != QMI_TYPE_IND)
			continue;

		switch (mid) {
		case QMI_UIM_REMOTE_CONNECT_IND:
			printf("ind CONNECT -> sending CARD_INSERTED with ATR\n");
			qmi_send_event(qfd, svc, UIM_REMOTE_CARD_INSERTED, slot,
				       atr, (size_t)atr_len);
			break;
		case QMI_UIM_REMOTE_DISCONNECT_IND:
			printf("ind DISCONNECT -> vpcd power off\n");
			vpcd_send_ctrl(vfd, VPCD_CTRL_OFF);
			break;
		case QMI_UIM_REMOTE_POWER_DOWN_IND:
			printf("ind POWER_DOWN -> vpcd power off\n");
			vpcd_send_ctrl(vfd, VPCD_CTRL_OFF);
			break;
		case QMI_UIM_REMOTE_POWER_UP_IND:
		case QMI_UIM_REMOTE_RESET_IND:
			printf("ind %s -> vpcd reset + ATR\n",
			       mid == QMI_UIM_REMOTE_RESET_IND ? "RESET" : "POWER_UP");
			vpcd_send_ctrl(vfd, VPCD_CTRL_RESET);
			atr_len = vpcd_transact(vfd, &ctrl_atr, 1, atr, sizeof(atr));
			if (atr_len > 0)
				qmi_send_event(qfd, svc, UIM_REMOTE_CARD_RESET, slot,
					       atr, (size_t)atr_len);
			break;
		case QMI_UIM_REMOTE_APDU_IND: {
			uint32_t apdu_id = 0;
			const uint8_t *cmd = NULL;
			size_t cmd_len = 0;
			size_t off = 7;
			while (off + 3 <= (size_t)n) {
				uint8_t t = buf[off];
				uint16_t l = buf[off + 1] | (buf[off + 2] << 8);
				off += 3;
				if (off + l > (size_t)n)
					break;
				if (t == 0x02 && l == 4) {
					memcpy(&apdu_id, buf + off, 4);
				} else if (t == 0x03 && l >= 2) {
					uint16_t cl = buf[off] | (buf[off + 1] << 8);
					if (2 + cl <= l) {
						cmd = buf + off + 2;
						cmd_len = cl;
					}
				}
				off += l;
			}
			if (!cmd || !cmd_len) {
				hexdump("ind APDU (unparsed)", buf + 7, (size_t)(n - 7));
				break;
			}
			hexdump("APDU C->", cmd, cmd_len);
			int rlen = vpcd_transact(vfd, cmd, cmd_len, rsp, sizeof(rsp));
			if (rlen >= 0) {
				hexdump("APDU R<-", rsp, (size_t)rlen);
				if (rlen == 2 && (rsp[0] == 0x61 || rsp[0] == 0x9f)) {
					uint8_t get_rsp[5] = {
						cmd[0], 0xc0, 0x00, 0x00, rsp[1]
					};
					hexdump("APDU GET_RSP C->", get_rsp, sizeof(get_rsp));
					rlen = vpcd_transact(vfd, get_rsp, sizeof(get_rsp),
							     rsp, sizeof(rsp));
					if (rlen >= 0)
						hexdump("APDU GET_RSP R<-", rsp, (size_t)rlen);
				}
			}
			if (rlen >= 0) {
				qmi_send_apdu_rsp(qfd, svc, slot, 0, apdu_id, rsp, (size_t)rlen);
			} else {
				qmi_send_apdu_rsp(qfd, svc, slot, 1, apdu_id, NULL, 0);
			}
			break;
		}
		default:
			printf("ind unknown msg=0x%04x\n", mid);
			hexdump("  payload", buf + 7, (size_t)(n - 7));
			break;
		}
	}
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	struct sockaddr_qrtr me, svc;
	int fd = qrtr_open(&me);
	if (fd < 0)
		return 1;
	if (qrtr_lookup_svc(fd, &me, QMI_UIM_REMOTE_SVC_ID, &svc) < 0) {
		fprintf(stderr, "QMI_UIM_REMOTE (0x%x) not found on QRTR\n", QMI_UIM_REMOTE_SVC_ID);
		close(fd);
		return 1;
	}
	printf("found QMI_UIM_REMOTE (0x%x) at node=%u port=%u\n",
	       QMI_UIM_REMOTE_SVC_ID, svc.sq_node, svc.sq_port);

	if (argc >= 2 && strcmp(argv[1], "--probe") == 0) {
		printf("\n[1] QMI_GET_SUPPORTED_MSGS (0x001E)\n");
		qmi_send(fd, &svc, QMI_MSG_GET_SUPPORTED_MSGS, NULL, 0);
		qmi_recv_dump(fd, "resp", 2000);

		printf("\n[2] QMI_UIM_REMOTE_RESET_REQ (0x0020)\n");
		qmi_send(fd, &svc, QMI_UIM_REMOTE_RESET_REQ, NULL, 0);
		qmi_recv_dump(fd, "resp", 2000);
	} else if (argc >= 2 && strcmp(argv[1], "--test-event") == 0) {
		uint32_t slot = (argc >= 3) ? (uint32_t)atoi(argv[2]) : 1;
		printf("\n[1] QMI_UIM_REMOTE_EVENT_REQ (0x0021) CONNECTION_AVAILABLE slot=%u\n", slot);
		qmi_send_event(fd, &svc, UIM_REMOTE_CONN_AVAILABLE, slot, NULL, 0);
		for (int i = 0; i < 4; i++)
			qmi_recv_dump(fd, "rx", 1500);
	} else if (argc >= 4 && strcmp(argv[1], "--vpcd") == 0) {
		const char *ip = argv[2];
		int port = atoi(argv[3]);
		uint32_t slot = (argc >= 5) ? (uint32_t)atoi(argv[4]) : 1;
		int rc = run_vpcd_bridge(fd, &svc, ip, port, slot);
		close(fd);
		return rc;
	} else {
		fprintf(stderr, "usage: %s --probe | --test-event [slot] | --vpcd <ip> <port> [slot]\n",
			argv[0]);
		close(fd);
		return 1;
	}

	close(fd);
	return 0;
}
