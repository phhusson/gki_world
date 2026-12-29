// SPDX-License-Identifier: BSD-3-Clause
#define _GNU_SOURCE
#include <errno.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static struct rtattr *add_attr(struct nlmsghdr *n, int maxlen, int type, const void *data, int alen)
{
	int len = RTA_LENGTH(alen);
	struct rtattr *rta;
	if ((int)NLMSG_ALIGN(n->nlmsg_len) + RTA_ALIGN(len) > maxlen) {
		fprintf(stderr, "attr overflow\n");
		exit(1);
	}
	rta = (struct rtattr *)((char *)n + NLMSG_ALIGN(n->nlmsg_len));
	rta->rta_type = type;
	rta->rta_len = len;
	if (alen && data)
		memcpy(RTA_DATA(rta), data, alen);
	n->nlmsg_len = NLMSG_ALIGN(n->nlmsg_len) + RTA_ALIGN(len);
	return rta;
}

int main(int argc, char **argv)
{
	const char *parent = (argc > 1) ? argv[1] : "rmnet_ipa0";
	const char *name   = (argc > 2) ? argv[2] : "rmnet0";
	uint16_t mux_id    = (argc > 3) ? (uint16_t)atoi(argv[3]) : 1;

	uint32_t link_idx = if_nametoindex(parent);
	if (!link_idx) {
		fprintf(stderr, "if_nametoindex(%s): %s\n", parent, strerror(errno));
		return 1;
	}

	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0) { perror("socket"); return 1; }

	struct {
		struct nlmsghdr n;
		struct ifinfomsg i;
		char buf[512];
	} req;
	memset(&req, 0, sizeof(req));
	req.n.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
	req.n.nlmsg_type = RTM_NEWLINK;
	req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
	req.n.nlmsg_seq = 1;
	req.i.ifi_family = AF_UNSPEC;

	add_attr(&req.n, sizeof(req), IFLA_IFNAME, name, (int)strlen(name) + 1);
	add_attr(&req.n, sizeof(req), IFLA_LINK, &link_idx, sizeof(link_idx));

	struct rtattr *linkinfo = add_attr(&req.n, sizeof(req), IFLA_LINKINFO, NULL, 0);
	add_attr(&req.n, sizeof(req), IFLA_INFO_KIND, "rmnet", 6);
	struct rtattr *infodata = add_attr(&req.n, sizeof(req), IFLA_INFO_DATA, NULL, 0);
	add_attr(&req.n, sizeof(req), IFLA_RMNET_MUX_ID, &mux_id, sizeof(mux_id));
	/* IPA v3.1 sets .checksum = true, .qmap = true (MAPv4, 8-byte UL hdr). */
	struct ifla_rmnet_flags rflags = {
		.flags = RMNET_FLAGS_INGRESS_DEAGGREGATION |
			 RMNET_FLAGS_INGRESS_MAP_CKSUMV4 |
			 RMNET_FLAGS_EGRESS_MAP_CKSUMV4,
		.mask  = RMNET_FLAGS_INGRESS_DEAGGREGATION |
			 RMNET_FLAGS_INGRESS_MAP_CKSUMV4 |
			 RMNET_FLAGS_EGRESS_MAP_CKSUMV4,
	};
	if (argc > 4) {
		uint32_t f = (uint32_t)strtoul(argv[4], NULL, 0);
		rflags.flags = f;
		rflags.mask = f;
	}
	add_attr(&req.n, sizeof(req), IFLA_RMNET_FLAGS, &rflags, sizeof(rflags));
	infodata->rta_len = (unsigned short)((char *)&req + NLMSG_ALIGN(req.n.nlmsg_len) - (char *)infodata);
	linkinfo->rta_len = (unsigned short)((char *)&req + NLMSG_ALIGN(req.n.nlmsg_len) - (char *)linkinfo);

	if (send(fd, &req, req.n.nlmsg_len, 0) < 0) { perror("send"); return 1; }

	char rbuf[4096];
	ssize_t n = recv(fd, rbuf, sizeof(rbuf), 0);
	if (n < (ssize_t)sizeof(struct nlmsghdr)) { perror("recv"); return 1; }
	struct nlmsghdr *h = (struct nlmsghdr *)rbuf;
	if (h->nlmsg_type == NLMSG_ERROR) {
		struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(h);
		if (err->error) {
			fprintf(stderr, "RTM_NEWLINK failed: %s (%d)\n", strerror(-err->error), err->error);
			return 1;
		}
	}
	printf("created %s on %s (mux_id=%u)\n", name, parent, mux_id);
	close(fd);
	return 0;
}
