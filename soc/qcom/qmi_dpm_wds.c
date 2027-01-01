// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Qualcomm QMI_DPM + QMI_WDA + QMI_WDS cellular data bring-up helper
 * for mainline IPA v3.5.1+ (rmnet_ipa0 -> rmnet_data0, QMAPv4).
 *
 * Usage:
 *   qmi_dpm_wds [apn] [4|6]
 *
 * Example:
 *   qmi_dpm_wds free 4
 *   qmi_dpm_wds free 6
 */

#include <arpa/inet.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/qrtr.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define QMI_SVC_WDS 0x01
#define QMI_SVC_WDA 0x1A
#define QMI_SVC_DPM 0x2F

#define QMI_EP_TYPE_EMBEDDED 4
#define QMI_IFACE_ID         1
#define IPA_CONSUMER_PIPE    2   /* AP modem_tx -> IPA consumer */
#define IPA_PRODUCER_PIPE    10  /* AP modem_rx <- IPA producer */

#ifndef RMNET_FLAGS_INGRESS_DEAGGREGATION
#define RMNET_FLAGS_INGRESS_DEAGGREGATION (1U << 0)
#define RMNET_FLAGS_INGRESS_MAP_CKSUMV4   (1U << 2)
#define RMNET_FLAGS_EGRESS_MAP_CKSUMV4    (1U << 3)
#endif

static uint16_t g_txn;

static int qmi_lookup(int fd, uint32_t svc, struct sockaddr_qrtr *out)
{
	struct sockaddr_qrtr me = {0}, ns = {0};
	socklen_t sl = sizeof(me);

	getsockname(fd, (struct sockaddr *)&me, &sl);
	ns.sq_family = AF_QIPCRTR;
	ns.sq_node = me.sq_node;
	ns.sq_port = QRTR_PORT_CTRL;
	struct qrtr_ctrl_pkt pkt = {
		.cmd = QRTR_TYPE_NEW_LOOKUP,
		.server.service = svc,
	};
	sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ns, sizeof(ns));
	struct timeval tv = { .tv_sec = 2 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	int found = 0;

	for (;;) {
		struct qrtr_ctrl_pkt r;

		if (recv(fd, &r, sizeof(r), 0) < (ssize_t)sizeof(r))
			break;
		if (r.cmd == QRTR_TYPE_NEW_SERVER && r.server.service == svc) {
			memset(out, 0, sizeof(*out));
			out->sq_family = AF_QIPCRTR;
			out->sq_node = r.server.node;
			out->sq_port = r.server.port;
			found = 1;
		} else if (r.cmd == QRTR_TYPE_NEW_SERVER &&
			   r.server.service == 0 && r.server.node == 0) {
			break;
		}
	}
	return found ? 0 : -1;
}

static uint16_t qmi_dump(int fd, const struct sockaddr_qrtr *dst, uint16_t mid,
			 const uint8_t *tlvs, size_t tlen, const char *name,
			 int timeout_sec, uint16_t *out_txn)
{
	uint8_t pkt[512], rx[1024];
	uint16_t txn = ++g_txn;

	if (out_txn)
		*out_txn = txn;
	pkt[0] = 0;
	pkt[1] = txn & 0xff;
	pkt[2] = txn >> 8;
	pkt[3] = mid & 0xff;
	pkt[4] = mid >> 8;
	pkt[5] = tlen & 0xff;
	pkt[6] = tlen >> 8;
	if (tlen)
		memcpy(pkt + 7, tlvs, tlen);
	sendto(fd, pkt, 7 + tlen, 0, (const struct sockaddr *)dst, sizeof(*dst));

	struct timeval tv = { .tv_sec = timeout_sec };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	for (;;) {
		struct sockaddr_qrtr src;
		socklen_t sl = sizeof(src);
		ssize_t n = recvfrom(fd, rx, sizeof(rx), 0, (struct sockaddr *)&src, &sl);

		if (n < 7) {
			printf("%s: timeout (%ds)\n", name, timeout_sec);
			return 0xffff;
		}
		if (src.sq_port == QRTR_PORT_CTRL)
			continue;
		uint16_t rmid = rx[3] | (rx[4] << 8);
		if (rx[0] != 0x02 || rmid != mid) {
			printf("  [RX type=0x%02x msg=0x%04x (%zd B)]: ",
			       rx[0], rmid, n - 7);
			for (ssize_t i = 7; i < n; i++)
				printf("%02x ", rx[i]);
			printf("\n");
			continue;
		}
		uint16_t err = 0;
		printf("=== %s (0x%04x, %zd B) ===\n", name, mid, n - 7);
		for (ssize_t off = 7; off + 3 <= n; ) {
			uint8_t t = rx[off];
			uint16_t l = rx[off + 1] | (rx[off + 2] << 8);

			off += 3;
			if (off + l > n)
				break;
			if (t == 0x02 && l == 4)
				err = rx[off + 2] | (rx[off + 3] << 8);
			printf("  TLV 0x%02x (%u B): ", t, l);
			for (uint16_t i = 0; i < l; i++)
				printf("%02x ", rx[off + i]);
			if (mid == 0x002D &&
			    (t == 0x15 || t == 0x16 || t == 0x1e || t == 0x20 || t == 0x21) &&
			    l == 4) {
				uint32_t ip;
				char s[INET_ADDRSTRLEN];

				memcpy(&ip, rx + off, 4);
				ip = htonl(ip);
				inet_ntop(AF_INET, &ip, s, sizeof(s));
				printf(" (%s)", s);
			} else if (mid == 0x002D && (t == 0x25 || t == 0x26) && l == 17) {
				char s[INET6_ADDRSTRLEN];

				inet_ntop(AF_INET6, rx + off, s, sizeof(s));
				printf(" (%s/%u)", s, rx[off + 16]);
			} else if (mid == 0x002D && (t == 0x27 || t == 0x28) && l == 16) {
				char s[INET6_ADDRSTRLEN];

				inet_ntop(AF_INET6, rx + off, s, sizeof(s));
				printf(" (%s)", s);
			} else if (mid == 0x002D && t == 0x29 && l == 4) {
				uint32_t mtu;

				memcpy(&mtu, rx + off, 4);
				printf(" (mtu=%u)", mtu);
			}
			printf("\n");
			off += l;
		}
		return err;
	}
}

static int add_attr(struct nlmsghdr *nlh, size_t max, int type,
		    const void *data, size_t len)
{
	struct rtattr *rta = (struct rtattr *)((char *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));
	size_t alen = RTA_LENGTH(len);

	if (NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(alen) > max)
		return -1;
	rta->rta_type = (unsigned short)type;
	rta->rta_len = (unsigned short)alen;
	if (len)
		memcpy(RTA_DATA(rta), data, len);
	nlh->nlmsg_len = NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(alen);
	return 0;
}

static int create_rmnet_data0(void)
{
	int ifidx = (int)if_nametoindex("rmnet_ipa0");

	if (ifidx <= 0) {
		printf("rmnet_ipa0 not found\n");
		return -1;
	}
	if (if_nametoindex("rmnet_data0") > 0) {
		printf("rmnet_data0 already exists\n");
		return 0;
	}

	int nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (nl < 0) {
		perror("netlink");
		return -1;
	}

	char buf[512];
	memset(buf, 0, sizeof(buf));
	struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
	nlh->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
	nlh->nlmsg_type = RTM_NEWLINK;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
	nlh->nlmsg_seq = 1;

	uint32_t link = (uint32_t)ifidx;
	add_attr(nlh, sizeof(buf), IFLA_LINK, &link, sizeof(link));
	add_attr(nlh, sizeof(buf), IFLA_IFNAME, "rmnet_data0", strlen("rmnet_data0") + 1);

	struct rtattr *linkinfo = (struct rtattr *)((char *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));
	add_attr(nlh, sizeof(buf), IFLA_LINKINFO, NULL, 0);
	add_attr(nlh, sizeof(buf), IFLA_INFO_KIND, "rmnet", strlen("rmnet") + 1);

	struct rtattr *infodata = (struct rtattr *)((char *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));
	add_attr(nlh, sizeof(buf), IFLA_INFO_DATA, NULL, 0);
	uint16_t mux_id = 1;
	add_attr(nlh, sizeof(buf), 1 /* IFLA_RMNET_MUX_ID */, &mux_id, sizeof(mux_id));
	struct {
		uint32_t flags;
		uint32_t mask;
	} rflags = {
		.flags = RMNET_FLAGS_INGRESS_DEAGGREGATION |
			 RMNET_FLAGS_INGRESS_MAP_CKSUMV4 |
			 RMNET_FLAGS_EGRESS_MAP_CKSUMV4,
		.mask  = RMNET_FLAGS_INGRESS_DEAGGREGATION |
			 RMNET_FLAGS_INGRESS_MAP_CKSUMV4 |
			 RMNET_FLAGS_EGRESS_MAP_CKSUMV4,
	};
	add_attr(nlh, sizeof(buf), 2 /* IFLA_RMNET_FLAGS */, &rflags, sizeof(rflags));

	infodata->rta_len = (unsigned short)((char *)nlh + nlh->nlmsg_len - (char *)infodata);
	linkinfo->rta_len = (unsigned short)((char *)nlh + nlh->nlmsg_len - (char *)linkinfo);

	send(nl, buf, nlh->nlmsg_len, 0);
	ssize_t n = recv(nl, buf, sizeof(buf), 0);
	close(nl);
	if (n >= (ssize_t)(sizeof(struct nlmsghdr) + sizeof(struct nlmsgerr))) {
		struct nlmsgerr *err = (struct nlmsgerr *)(buf + sizeof(struct nlmsghdr));
		printf("RTM_NEWLINK(rmnet_data0, mux_id=1, flags=0x%x) -> err=%d\n",
		       rflags.flags, err->error);
		return err->error;
	}
	return -1;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const char *apn = (argc >= 2) ? argv[1] : "free";
	uint8_t ip_fam = (argc >= 3 && atoi(argv[2]) == 6) ? 6 : 4;

	int fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket(AF_QIPCRTR)");
		return 1;
	}
	struct sockaddr_qrtr dpm, wda, wds;

	create_rmnet_data0();

	if (qmi_lookup(fd, QMI_SVC_DPM, &dpm) == 0) {
		printf("found QMI_DPM (0x2F) at node=%u port=%u\n",
		       dpm.sq_node, dpm.sq_port);
		uint32_t ep_type = QMI_EP_TYPE_EMBEDDED;
		uint32_t iface_id = QMI_IFACE_ID;
		uint32_t rx_ep = IPA_CONSUMER_PIPE;
		uint32_t tx_ep = IPA_PRODUCER_PIPE;

		uint8_t t[32];
		size_t off = 0;
		uint16_t t11len = 1 + 16;
		t[off++] = 0x11;
		t[off++] = t11len & 0xff;
		t[off++] = t11len >> 8;
		t[off++] = 0x01;
		memcpy(t + off, &ep_type, 4); off += 4;
		memcpy(t + off, &iface_id, 4); off += 4;
		memcpy(t + off, &rx_ep, 4); off += 4;
		memcpy(t + off, &tx_ep, 4); off += 4;

		qmi_dump(fd, &dpm, 0x0020, t, off,
			 "DPM_OPEN_PORT(ep4/1,rx2/tx10)", 5, NULL);
	}

	if (qmi_lookup(fd, QMI_SVC_WDA, &wda) == 0) {
		uint8_t t[] = {
			0x10, 0x01, 0x00, 0x00,                        /* QoS format = 0 */
			0x11, 0x04, 0x00, 0x02, 0, 0, 0,               /* Raw-IP */
			0x12, 0x04, 0x00, 0x08, 0, 0, 0,               /* UL QMAPv4 */
			0x13, 0x04, 0x00, 0x08, 0, 0, 0,               /* DL QMAPv4 */
			0x15, 0x04, 0x00, 10, 0, 0, 0,                 /* DL max datagrams */
			0x16, 0x04, 0x00, 0x00, 0x10, 0, 0,            /* DL max size = 4096 */
			0x17, 0x08, 0x00, 0x04, 0, 0, 0, 0x01, 0, 0, 0,/* EMBEDDED, iface=1 */
		};
		qmi_dump(fd, &wda, 0x0020, t, sizeof(t),
			 "WDA_SET_DATA_FORMAT(QMAPv4,ep4/1)", 5, NULL);
	}

	if (qmi_lookup(fd, QMI_SVC_WDS, &wds) == 0) {
		uint8_t bm[] = {
			0x10, 0x08, 0x00, 0x04, 0, 0, 0, 0x01, 0, 0, 0, /* EMBEDDED, iface=1 */
			0x11, 0x01, 0x00, 0x01,                         /* mux_id = 1 */
		};
		qmi_dump(fd, &wds, 0x00A2, bm, sizeof(bm),
			 "WDS_BIND_MUX(ep4/1,mux1)", 5, NULL);

		uint8_t ipf[] = { 0x01, 0x01, 0x00, ip_fam };
		qmi_dump(fd, &wds, 0x004D, ipf, sizeof(ipf),
			 ip_fam == 6 ? "WDS_SET_IP_FAMILY(6)" : "WDS_SET_IP_FAMILY(4)",
			 5, NULL);

		uint8_t s[64];
		size_t o = 0;
		uint16_t al = (uint16_t)strlen(apn);
		s[o++] = 0x14; s[o++] = al & 0xff; s[o++] = al >> 8;
		memcpy(s + o, apn, al); o += al;
		s[o++] = 0x19; s[o++] = 0x01; s[o++] = 0x00; s[o++] = ip_fam;
		uint16_t start_txn = 0;
		uint16_t err = qmi_dump(fd, &wds, 0x0020, s, o,
					"WDS_START_NETWORK_INTERFACE", 25, &start_txn);
		if (err == 0xffff && start_txn) {
			uint8_t ab[] = { 0x01, 0x02, 0x00, start_txn & 0xff, start_txn >> 8 };
			qmi_dump(fd, &wds, 0x0021, ab, sizeof(ab), "WDS_ABORT", 3, NULL);
		}

		uint8_t gs[] = { 0x10, 0x04, 0x00, 0xff, 0xff, 0x01, 0x00 };
		qmi_dump(fd, &wds, 0x002D, gs, sizeof(gs),
			 "WDS_GET_CURRENT_SETTINGS", 5, NULL);
		qmi_dump(fd, &wds, 0x0022, NULL, 0,
			 "WDS_GET_PKT_SRVC_STATUS", 5, NULL);
		printf("holding WDS+DPM open...\n");
		sleep(300);
	}
	close(fd);
	return 0;
}
