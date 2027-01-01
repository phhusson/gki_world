// SPDX-License-Identifier: GPL-2.0-only
/*
 * u8500-vpcd.c - Expose ST-Ericsson U8500 physical SIM over TCP (vpcd protocol)
 * while keeping the cellular modem in airplane mode (RF OFF).
 *
 * Talks directly to the DB8500 modem's PN_UICC (0x8C) ISI server over Linux
 * AF_PHONET (shrm0) using the modem's native Bluetooth SAP / direct APDU mode:
 *   - UICC_CONNECTOR_REQ (0x0F / 0x32): disconnect SIM from internal modem host
 *   - UICC_APDU_REQ      (0x15 / 0x53): power on/off, cold/warm reset (sb 0x0019)
 *   - UICC_APDU_REQ      (0x15 / 0x52): get ATR (sb 0x0014)
 *   - UICC_APDU_REQ      (0x15 / 0x51): raw ISO 7816 C-APDU <-> R-APDU (sb 0x0014)
 *
 * vpcd wire format (TCP, compatible with vsmartcard vpcd and qcom uim_remote):
 *   Each frame is [u16 big-endian len][payload bytes].
 *   Control frames (len == 1, sent by client, no response except 0x04):
 *     0x00 = power off
 *     0x01 = power on
 *     0x02 = reset
 *     0x04 = get ATR (server replies with [u16 BE len][ATR])
 *   Any other frame (len > 1) is a raw ISO 7816 C-APDU;
 *   server replies with [u16 BE len][R-APDU].
 *
 * Usage:
 *   u8500-vpcd [-b <bind_ip>] [-p <port>] [-v] [--keep-rf]
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/phonet.h>
#include <unistd.h>

#define PN_DEV_HOST		0x00
#define PN_DEV_MODEM		0x60
#define PN_COMMGR		0x10
#define PN_UICC			0x8C
#define PN_MODEM_MCE		0xC2

/* PN_MODEM_MCE messages */
#define MCE_RF_STATE_REQ	0x03
#define MCE_RF_STATE_RESP	0x04
#define MCE_RF_STATE_QUERY_REQ	0x05
#define MCE_RF_STATE_QUERY_RESP	0x06
#define MCE_RF_OFF		0x00

/* PN_UICC messages */
#define UICC_CARD_REQ		0x03
#define UICC_CARD_RESP		0x04
#define UICC_CARD_IND		0x05
#define UICC_CONNECTOR_REQ	0x0F
#define UICC_CONNECTOR_RESP	0x10
#define UICC_APDU_REQ		0x15
#define UICC_APDU_RESP		0x16
#define UICC_APDU_RESET_IND	0x17

/* UICC service types */
#define UICC_CONNECTOR_CONNECT		0x31
#define UICC_CONNECTOR_DISCONNECT	0x32
#define UICC_APDU_SEND			0x51
#define UICC_APDU_ATR_GET		0x52
#define UICC_APDU_CONTROL		0x53

/* UICC subblocks */
#define UICC_SB_APDU			0x0014
#define UICC_SB_APDU_SAP_CTRL		0x0019

/* UICC_SB_APDU_SAP_CTRL actions (byte4, byte5 = 2) */
#define UICC_SAP_COLDRESET		0x00
#define UICC_SAP_WARMRESET		0x01
#define UICC_SAP_POWERON		0x02
#define UICC_SAP_POWEROFF		0x03

/* vpcd control commands */
#define VPCD_CTRL_OFF			0x00
#define VPCD_CTRL_ON			0x01
#define VPCD_CTRL_RESET			0x02
#define VPCD_CTRL_ATR			0x04

static volatile sig_atomic_t g_stop;
static uint8_t g_tid = 1;
static int g_verbose;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint8_t next_tid(void)
{
	uint8_t t = g_tid++;
	if (t == 0)
		t = g_tid++;
	return t;
}

static void hexdump(const char *tag, const uint8_t *buf, size_t len)
{
	printf("%s (%zu B):", tag, len);
	for (size_t i = 0; i < len; i++)
		printf(" %02x", buf[i]);
	printf("\n");
	fflush(stdout);
}

static int setup_shrm0_phonet(void)
{
	unsigned int ifindex = if_nametoindex("shrm0");
	int s, nl;

	if (ifindex == 0) {
		perror("if_nametoindex(shrm0)");
		return -1;
	}

	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s >= 0) {
		struct ifreq ifr;

		memset(&ifr, 0, sizeof(ifr));
		strncpy(ifr.ifr_name, "shrm0", IFNAMSIZ - 1);
		if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
			ifr.ifr_flags |= IFF_UP;
			ioctl(s, SIOCSIFFLAGS, &ifr);
		}
		close(s);
	}

	nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (nl < 0)
		return -1;

	struct {
		struct nlmsghdr nlh;
		struct ifaddrmsg ifa;
		struct rtattr rta;
		uint8_t addr;
		uint8_t pad[3];
	} req;
	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg)) + RTA_LENGTH(1);
	req.nlh.nlmsg_type = RTM_NEWADDR;
	req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE;
	req.nlh.nlmsg_seq = 1;
	req.ifa.ifa_family = AF_PHONET;
	req.ifa.ifa_index = ifindex;
	req.rta.rta_type = IFA_LOCAL;
	req.rta.rta_len = RTA_LENGTH(1);
	req.addr = PN_DEV_HOST;

	if (send(nl, &req, req.nlh.nlmsg_len, 0) >= 0) {
		uint8_t resp[256];
		(void)recv(nl, resp, sizeof(resp), 0);
	}
	close(nl);
	return 0;
}

static int pn_send(int fd, uint8_t res, const uint8_t *msg, size_t len)
{
	struct sockaddr_pn dst;

	memset(&dst, 0, sizeof(dst));
	dst.spn_family = AF_PHONET;
	dst.spn_dev = PN_DEV_MODEM;
	dst.spn_obj = 0x00;
	dst.spn_resource = res;
	if (g_verbose)
		hexdump("ISI TX", msg, len);
	return (int)sendto(fd, msg, len, 0, (struct sockaddr *)&dst, sizeof(dst));
}

static int pn_wait(int fd, uint8_t want_res, int want_tid, int want_msgid,
		   uint8_t *out, size_t out_cap, int timeout_ms)
{
	int elapsed = 0;

	while (elapsed < timeout_ms && !g_stop) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int r = poll(&pfd, 1, 100);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0) {
			elapsed += 100;
			continue;
		}

		uint8_t buf[2048];
		struct sockaddr_pn src;
		socklen_t sl = sizeof(src);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0,
				     (struct sockaddr *)&src, &sl);
		if (n <= 0)
			continue;
		if (g_verbose) {
			char tag[64];
			snprintf(tag, sizeof(tag), "ISI RX res=0x%02x", src.spn_resource);
			hexdump(tag, buf, (size_t)n);
		}
		if (want_res != 0 && src.spn_resource != want_res)
			continue;
		if (want_tid >= 0 && (n < 1 || buf[0] != (uint8_t)want_tid))
			continue;
		if (want_msgid >= 0 && (n < 2 || buf[1] != (uint8_t)want_msgid))
			continue;
		size_t cp = ((size_t)n < out_cap) ? (size_t)n : out_cap;
		if (out && cp)
			memcpy(out, buf, cp);
		return (int)cp;
	}
	return 0;
}

static int uicc_subscribe(int fd)
{
	uint8_t sub[] = { 0x00, 0x10, 0x01, PN_UICC };

	return pn_send(fd, PN_COMMGR, sub, sizeof(sub));
}

static void mce_ensure_rf_off(int fd)
{
	uint8_t tid = next_tid();
	uint8_t q[] = { tid, MCE_RF_STATE_QUERY_REQ, 0x00, 0x00 };
	uint8_t rx[64];
	int n;

	pn_send(fd, PN_MODEM_MCE, q, sizeof(q));
	n = pn_wait(fd, PN_MODEM_MCE, tid, -1, rx, sizeof(rx), 2000);
	if (n >= 3 && rx[1] == MCE_RF_STATE_QUERY_RESP && rx[2] == MCE_RF_OFF) {
		printf("u8500-vpcd: modem RF already OFF (airplane mode)\n");
		return;
	}

	/* Explicitly command RF OFF */
	tid = next_tid();
	uint8_t off[] = { tid, MCE_RF_STATE_REQ, MCE_RF_OFF, 0x00 };
	pn_send(fd, PN_MODEM_MCE, off, sizeof(off));
	n = pn_wait(fd, PN_MODEM_MCE, tid, MCE_RF_STATE_RESP, rx, sizeof(rx), 3000);
	printf("u8500-vpcd: forced modem RF OFF (resp=%d B, status=0x%02x)\n",
	       n, n >= 3 ? rx[2] : 0xff);
}

static int uicc_sap_ctrl(int fd, uint8_t action, int wait_reset_ind)
{
	uint8_t tid = next_tid();
	uint8_t msg[12] = {
		tid, UICC_APDU_REQ, UICC_APDU_CONTROL, 0x01,
		0x00, UICC_SB_APDU_SAP_CTRL, 0x00, 0x08,
		action, 0x02, 0x00, 0x00
	};
	uint8_t rx[64];
	int n;

	if (pn_send(fd, PN_UICC, msg, sizeof(msg)) < 0)
		return -1;
	n = pn_wait(fd, PN_UICC, tid, UICC_APDU_RESP, rx, sizeof(rx), 5000);
	if (n < 4) {
		fprintf(stderr, "u8500-vpcd: SAP ctrl(act=%u) timeout\n", action);
		return -1;
	}
	if (rx[3] != 0x00) {
		fprintf(stderr, "u8500-vpcd: SAP ctrl(act=%u) failed status=0x%02x detail=0x%02x\n",
			action, rx[3], n >= 5 ? rx[4] : 0);
		return -1;
	}
	if (wait_reset_ind) {
		/* Wait briefly for UICC_APDU_RESET_IND (0x17) indicating card ready */
		(void)pn_wait(fd, PN_UICC, -1, UICC_APDU_RESET_IND, rx, sizeof(rx), 2000);
	}
	return 0;
}

static int uicc_extract_apdu_sb(const uint8_t *rx, int n,
				uint8_t *out, size_t out_cap)
{
	if (n < 8)
		return -1;
	if (rx[3] != 0x00) {
		fprintf(stderr, "u8500-vpcd: UICC_APDU_RESP(0x%02x) error status=0x%02x detail=0x%02x\n",
			rx[2], rx[3], rx[4]);
		return -1;
	}
	uint8_t nsb = rx[7];
	int off = 8;

	for (uint8_t i = 0; i < nsb && off + 4 <= n; i++) {
		uint16_t sbid = ((uint16_t)rx[off] << 8) | rx[off + 1];
		uint16_t sblen = ((uint16_t)rx[off + 2] << 8) | rx[off + 3];

		if (sblen < 4 || off + sblen > n)
			break;
		if (sbid == UICC_SB_APDU && sblen >= 8) {
			uint16_t dlen = ((uint16_t)rx[off + 6] << 8) | rx[off + 7];
			if (8 + dlen <= sblen && dlen <= out_cap) {
				memcpy(out, rx + off + 8, dlen);
				return (int)dlen;
			}
			return -1;
		}
		off += sblen;
	}
	return -1;
}

static int uicc_sap_get_atr(int fd, uint8_t *atr, size_t cap)
{
	uint8_t tid = next_tid();
	uint8_t msg[4] = { tid, UICC_APDU_REQ, UICC_APDU_ATR_GET, 0x00 };
	uint8_t rx[512];
	int n;

	if (pn_send(fd, PN_UICC, msg, sizeof(msg)) < 0)
		return -1;
	n = pn_wait(fd, PN_UICC, tid, UICC_APDU_RESP, rx, sizeof(rx), 5000);
	return uicc_extract_apdu_sb(rx, n, atr, cap);
}

static int uicc_sap_send_apdu(int fd, const uint8_t *capdu, size_t clen,
			      uint8_t *rapdu, size_t rcap)
{
	uint8_t tx[1024];
	uint8_t rx[1024];
	size_t sblen = (8 + clen + 3) & ~3u;

	if (4 + sblen > sizeof(tx))
		return -1;

	uint8_t tid = next_tid();
	memset(tx, 0, 4 + sblen);
	tx[0] = tid;
	tx[1] = UICC_APDU_REQ;
	tx[2] = UICC_APDU_SEND;
	tx[3] = 0x01;
	tx[4] = (UICC_SB_APDU >> 8) & 0xff;
	tx[5] = UICC_SB_APDU & 0xff;
	tx[6] = (uint8_t)(sblen >> 8);
	tx[7] = (uint8_t)(sblen & 0xff);
	tx[8] = 0x00; /* apdu_type = 0 (standard SAP APDU) */
	tx[9] = 0x00;
	tx[10] = (uint8_t)(clen >> 8);
	tx[11] = (uint8_t)(clen & 0xff);
	memcpy(tx + 12, capdu, clen);

	if (pn_send(fd, PN_UICC, tx, 4 + sblen) < 0)
		return -1;
	int n = pn_wait(fd, PN_UICC, tid, UICC_APDU_RESP, rx, sizeof(rx), 10000);
	return uicc_extract_apdu_sb(rx, n, rapdu, rcap);
}

static int uicc_card_status(int fd)
{
	uint8_t tid = next_tid();
	uint8_t req[4] = { tid, UICC_CARD_REQ, 0xC5, 0x00 };
	uint8_t rx[64];
	int n;

	if (pn_send(fd, PN_UICC, req, sizeof(req)) < 0)
		return -1;
	n = pn_wait(fd, PN_UICC, tid, UICC_CARD_RESP, rx, sizeof(rx), 3000);
	if (n < 16 || rx[3] != 0x00)
		return -1;
	return rx[15];
}

static int uicc_enter_sap_mode(int fd, int *powered)
{
	uint8_t atr[64];
	uint8_t rx[64];
	int st = uicc_card_status(fd);

	printf("u8500-vpcd: UICC card status=0x%02x\n", st & 0xff);

	/*
	 * Card states seen in UICC_CARD_REQ(0xC5):
	 *   0x20 = attached to internal modem host (fresh boot)
	 *   0x22 = disconnected / SAP mode (may belong to a prior Phonet obj)
	 *   0x23 = disconnected / inactive
	 *
	 * Always re-claim ownership on this socket's Phonet object: if the card
	 * is not in 0x20, reconnect to the modem (0x31) first, then cleanly
	 * disconnect (0x32) and power on in SAP mode (0x53 / POWERON).
	 */
	if (st != 0x20) {
		uint8_t tid = next_tid();
		uint8_t conn[4] = { tid, UICC_CONNECTOR_REQ, UICC_CONNECTOR_CONNECT, 0x00 };
		pn_send(fd, PN_UICC, conn, sizeof(conn));
		(void)pn_wait(fd, PN_UICC, tid, UICC_CONNECTOR_RESP, rx, sizeof(rx), 3000);
		usleep(500000);
	}

	/* Disconnect SIM from internal modem host */
	uint8_t tid = next_tid();
	uint8_t disconn[4] = { tid, UICC_CONNECTOR_REQ, UICC_CONNECTOR_DISCONNECT, 0x00 };
	int n;

	pn_send(fd, PN_UICC, disconn, sizeof(disconn));
	n = pn_wait(fd, PN_UICC, tid, UICC_CONNECTOR_RESP, rx, sizeof(rx), 5000);
	if (n >= 4 && rx[3] == 0x00) {
		printf("u8500-vpcd: SIM disconnected from modem, waiting for UICC_CARD_IND...\n");
		(void)pn_wait(fd, PN_UICC, -1, UICC_CARD_IND, rx, sizeof(rx), 3000);
	} else {
		printf("u8500-vpcd: UICC_CONNECTOR_DISCONNECT resp n=%d status=0x%02x\n",
		       n, n >= 4 ? rx[3] : 0xff);
	}

	/* Power on card in SAP mode (or cold reset if already powered on) */
	if (uicc_sap_ctrl(fd, UICC_SAP_POWERON, 1) < 0) {
		if (uicc_sap_ctrl(fd, UICC_SAP_COLDRESET, 1) < 0)
			return -1;
	}
	int alen = uicc_sap_get_atr(fd, atr, sizeof(atr));
	if (alen <= 0)
		return -1;
	hexdump("u8500-vpcd: SIM ready in SAP mode, ATR", atr, (size_t)alen);
	*powered = 1;
	return 0;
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

static int vpcd_send_frame(int cfd, const uint8_t *data, size_t len)
{
	uint8_t hdr[2] = { (uint8_t)(len >> 8), (uint8_t)(len & 0xff) };

	if (write_all(cfd, hdr, 2) < 0)
		return -1;
	if (len && write_all(cfd, data, len) < 0)
		return -1;
	return 0;
}

static void serve_client(int cfd, int pnfd, int *powered)
{
	uint8_t buf[2048];
	uint8_t rsp[2048];

	while (!g_stop) {
		uint8_t hdr[2];

		if (read_all(cfd, hdr, 2) < 0)
			break;
		size_t len = ((size_t)hdr[0] << 8) | hdr[1];
		if (len > sizeof(buf)) {
			fprintf(stderr, "u8500-vpcd: oversized frame %zu B\n", len);
			break;
		}
		if (len && read_all(cfd, buf, len) < 0)
			break;

		if (len == 1) {
			uint8_t cmd = buf[0];

			switch (cmd) {
			case VPCD_CTRL_OFF:
				printf("vpcd CTRL: POWER_OFF\n");
				if (*powered) {
					if (uicc_sap_ctrl(pnfd, UICC_SAP_POWEROFF, 0) == 0)
						*powered = 0;
				}
				break;
			case VPCD_CTRL_ON:
				printf("vpcd CTRL: POWER_ON\n");
				if (*powered) {
					(void)uicc_sap_ctrl(pnfd, UICC_SAP_POWEROFF, 0);
					*powered = 0;
				}
				if (uicc_sap_ctrl(pnfd, UICC_SAP_POWERON, 1) == 0)
					*powered = 1;
				break;
			case VPCD_CTRL_RESET:
				printf("vpcd CTRL: RESET\n");
				if (*powered) {
					(void)uicc_sap_ctrl(pnfd, UICC_SAP_POWEROFF, 0);
					*powered = 0;
				}
				if (uicc_sap_ctrl(pnfd, UICC_SAP_POWERON, 1) == 0)
					*powered = 1;
				break;
			case VPCD_CTRL_ATR: {
				if (!*powered) {
					if (uicc_sap_ctrl(pnfd, UICC_SAP_POWERON, 1) == 0)
						*powered = 1;
				}
				int alen = uicc_sap_get_atr(pnfd, rsp, sizeof(rsp));
				if (alen < 0)
					alen = 0;
				hexdump("vpcd CTRL: ATR ->", rsp, (size_t)alen);
				if (vpcd_send_frame(cfd, rsp, (size_t)alen) < 0)
					return;
				break;
			}
			default:
				fprintf(stderr, "vpcd CTRL: unknown 0x%02x\n", cmd);
				break;
			}
		} else if (len > 1) {
			if (g_verbose)
				hexdump("vpcd APDU C->", buf, len);
			if (!*powered) {
				if (uicc_sap_ctrl(pnfd, UICC_SAP_POWERON, 1) == 0)
					*powered = 1;
			}
			int rlen = uicc_sap_send_apdu(pnfd, buf, len, rsp, sizeof(rsp));
			if (rlen < 0) {
				/* Return ISO 7816 technical error 6F 00 on failure */
				rsp[0] = 0x6F;
				rsp[1] = 0x00;
				rlen = 2;
			}
			if (g_verbose)
				hexdump("vpcd APDU R<-", rsp, (size_t)rlen);
			if (vpcd_send_frame(cfd, rsp, (size_t)rlen) < 0)
				return;
		}
	}
}

static int run_stdio_proxy(int port)
{
	int sfd = socket(AF_INET, SOCK_STREAM, 0);
	if (sfd < 0) {
		perror("socket(AF_INET)");
		return 1;
	}
	int one = 1;
	setsockopt(sfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("connect(127.0.0.1)");
		close(sfd);
		return 1;
	}

	struct pollfd pfds[2] = {
		{ .fd = STDIN_FILENO, .events = POLLIN },
		{ .fd = sfd,          .events = POLLIN },
	};
	uint8_t buf[2048];
	while (!g_stop) {
		int r = poll(pfds, 2, 1000);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0)
			continue;
		if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
			if (n <= 0)
				break;
			if (write_all(sfd, buf, (size_t)n) < 0)
				break;
		}
		if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t n = recv(sfd, buf, sizeof(buf), 0);
			if (n <= 0)
				break;
			size_t sent = 0;
			while (sent < (size_t)n) {
				ssize_t w = write(STDOUT_FILENO, buf + sent, (size_t)n - sent);
				if (w <= 0) {
					close(sfd);
					return 0;
				}
				sent += (size_t)w;
			}
		}
	}
	close(sfd);
	return 0;
}

int main(int argc, char **argv)
{
	const char *bind_ip = "0.0.0.0";
	int port = 35963;
	int keep_rf = 0;
	int stdio_proxy = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) {
			bind_ip = argv[++i];
		} else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
			port = atoi(argv[++i]);
		} else if (strcmp(argv[i], "-v") == 0) {
			g_verbose = 1;
		} else if (strcmp(argv[i], "--keep-rf") == 0) {
			keep_rf = 1;
		} else if (strcmp(argv[i], "--stdio-proxy") == 0) {
			stdio_proxy = 1;
		} else {
			fprintf(stderr, "Usage: %s [-b bind_ip] [-p port] [-v] [--keep-rf] [--stdio-proxy]\n", argv[0]);
			return 1;
		}
	}

	setvbuf(stdout, NULL, _IONBF, 0);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	if (stdio_proxy)
		return run_stdio_proxy(port);

	if (setup_shrm0_phonet() < 0)
		fprintf(stderr, "u8500-vpcd: warning: setup_shrm0_phonet failed (continuing)\n");

	int pnfd = socket(AF_PHONET, SOCK_DGRAM, 0);
	if (pnfd < 0) {
		perror("socket(AF_PHONET)");
		return 1;
	}
	struct sockaddr_pn me;
	memset(&me, 0, sizeof(me));
	me.spn_family = AF_PHONET;
	me.spn_dev = PN_DEV_HOST;
	if (bind(pnfd, (struct sockaddr *)&me, sizeof(me)) < 0) {
		perror("bind(AF_PHONET)");
		close(pnfd);
		return 1;
	}

	uicc_subscribe(pnfd);

	if (!keep_rf)
		mce_ensure_rf_off(pnfd);

	int powered = 0;
	if (uicc_enter_sap_mode(pnfd, &powered) < 0) {
		fprintf(stderr, "u8500-vpcd: failed to enter UICC SAP mode\n");
		close(pnfd);
		return 1;
	}

	int sfd = socket(AF_INET, SOCK_STREAM, 0);
	if (sfd < 0) {
		perror("socket(AF_INET)");
		close(pnfd);
		return 1;
	}
	int one = 1;
	setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, bind_ip, &addr.sin_addr) != 1) {
		fprintf(stderr, "invalid bind IP: %s\n", bind_ip);
		close(sfd);
		close(pnfd);
		return 1;
	}
	if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind(TCP)");
		close(sfd);
		close(pnfd);
		return 1;
	}
	if (listen(sfd, 4) < 0) {
		perror("listen");
		close(sfd);
		close(pnfd);
		return 1;
	}

	printf("u8500-vpcd: listening on %s:%d (modem RF=OFF, UICC SAP active)\n",
	       bind_ip, port);

	while (!g_stop) {
		struct pollfd pfd = { .fd = sfd, .events = POLLIN };
		int r = poll(&pfd, 1, 500);
		if (r <= 0)
			continue;

		struct sockaddr_in peer;
		socklen_t pl = sizeof(peer);
		int cfd = accept(sfd, (struct sockaddr *)&peer, &pl);
		if (cfd < 0)
			continue;

		setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		char ipstr[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &peer.sin_addr, ipstr, sizeof(ipstr));
		printf("u8500-vpcd: client connected from %s:%u\n",
		       ipstr, ntohs(peer.sin_port));

		serve_client(cfd, pnfd, &powered);

		printf("u8500-vpcd: client %s:%u disconnected\n",
		       ipstr, ntohs(peer.sin_port));
		close(cfd);
	}

	close(sfd);
	close(pnfd);
	return 0;
}
