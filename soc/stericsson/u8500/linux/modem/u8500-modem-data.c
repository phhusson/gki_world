// SPDX-License-Identifier: GPL-2.0-only
/*
 * u8500-modem-data.c - Userspace Phonet/ISI + GPDS + pep-gprs data bringup
 * helper for ST-Ericsson NovaThor U8500 (DB8500) integrated cellular modems.
 *
 * Drives the modem directly over mainline Linux AF_PHONET (`shrm0`) and
 * PN_PROTO_PIPE (`net/phonet/pep-gprs.c` -> `gprs0`):
 *   1. Brings `shrm0` UP and assigns Phonet local address 0x00 via RTM_NEWADDR.
 *   2. Waits for modem ISI servers (`PN_MODEM_INFO`) after COPS authentication.
 *   3. Powers RF ON (`PN_MODEM_MCE`) and waits for cellular registration
 *      (`PN_MODEM_NETWORK`: HOME or ROAMING).
 *   4. Subscribes to `PN_GPDS` (0x31) via `PN_COMMGR` (0x10), creates a GPDS
 *      context, connects a `PN_PROTO_PIPE` socket with `PNPIPE_ENCAP_IP`
 *      (attaching `gprs0`), configures LL + APN + optional PAP auth, activates
 *      the PDP context, extracts IPv4/IPv6 + DNS, and enables the pipe via
 *      `SIOCPNENABLEPIPE`.
 *   5. Writes interface/IP/DNS settings to `--env <path>` (default
 *      `/run/gprs.env`) and holds the pipe open until SIGTERM/SIGINT (or
 *      `--hold <sec>`), cleanly deactivating the PDP context on exit.
 *
 * Also provides `--patch-cops <src> <dst>` to redirect legacy
 * `/sys/block/mmcblk0boot0/{ro_lock,force_ro}` paths in a RAM copy of
 * `copsdaemon` to `/tmp/000000000000000000/{ro_lock,force_ro}` without
 * touching eMMC.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <linux/phonet.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define PN_DEV_HOST			0x00
#define PN_DEV_MODEM			0x60
#define PN_COMMGR			0x10
#define PN_GPDS				0x31
#define PN_MODEM_MCE			0xC2
#define PN_MODEM_INFO			0xC5
#define PN_MODEM_NETWORK		0xC8
#define PN_PIPE				0xD9
#ifndef SOL_PNPIPE
#define SOL_PNPIPE			275
#endif

/* GPDS ISI message IDs */
#define GPDS_LL_CONFIGURE_REQ		0x00
#define GPDS_LL_CONFIGURE_RESP		0x01
#define GPDS_CONTEXT_ID_CREATE_REQ	0x02
#define GPDS_CONTEXT_ID_CREATE_RESP	0x03
#define GPDS_CONTEXT_CONFIGURE_REQ	0x06
#define GPDS_CONTEXT_CONFIGURE_RESP	0x07
#define GPDS_CONTEXT_ACTIVATE_REQ	0x08
#define GPDS_CONTEXT_ACTIVATE_RESP	0x09
#define GPDS_CONTEXT_ACTIVATE_IND	0x0A
#define GPDS_CONTEXT_DEACTIVATE_REQ	0x0B
#define GPDS_CONTEXT_ACTIVATE_FAIL_IND	0x0C
#define GPDS_CONTEXT_DEACTIVATE_RESP	0x0D
#define GPDS_CONTEXT_DEACTIVATE_IND	0x0E
#define GPDS_CONTEXT_ACTIVATE_FAIL_IND2	0x1F
#define GPDS_CONTEXT_AUTH_REQ		0x33
#define GPDS_CONTEXT_AUTH_RESP		0x34

/* GPDS subblock IDs */
#define GPDS_COMP_INFO			0x00
#define GPDS_PDP_ADDRESS_INFO		0x04
#define GPDS_APN_INFO			0x05
#define GPDS_USER_NAME_INFO		0x0B
#define GPDS_PASSWORD_INFO		0x0C
#define GPDS_PDNS_ADDRESS_INFO		0x0D
#define GPDS_SDNS_ADDRESS_INFO		0x0E
#define GPDS_DNS_ADDRESS_REQ_INFO	0x90

static volatile sig_atomic_t g_stop;
static uint8_t g_tid = 1;
static int g_verbose;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void hexdump(const char *tag, const uint8_t *b, int n)
{
	int i;

	printf("%s (%d B):", tag, n);
	for (i = 0; i < n; i++)
		printf(" %02x", b[i]);
	printf("\n");
	fflush(stdout);
}

static int patch_copsdaemon(const char *src, const char *dst)
{
	static const char *const pairs[][2] = {
		{ "/sys/block/mmcblk0boot0/ro_lock",
		  "/tmp/000000000000000000/ro_lock" },
		{ "/sys/block/mmcblk0boot0/force_ro",
		  "/tmp/000000000000000000/force_ro" },
	};
	FILE *fi, *fo;
	long sz;
	uint8_t *buf;
	int i;

	fi = fopen(src, "rb");
	if (!fi) {
		perror("open copsdaemon");
		return -1;
	}
	fseek(fi, 0, SEEK_END);
	sz = ftell(fi);
	fseek(fi, 0, SEEK_SET);
	if (sz <= 0) {
		fclose(fi);
		return -1;
	}
	buf = malloc((size_t)sz);
	if (!buf) {
		fclose(fi);
		return -1;
	}
	if ((long)fread(buf, 1, (size_t)sz, fi) != sz) {
		free(buf);
		fclose(fi);
		return -1;
	}
	fclose(fi);

	for (i = 0; i < 2; i++) {
		size_t len = strlen(pairs[i][0]);
		uint8_t *p = buf;
		int count = 0;

		while ((p = memmem(p, (size_t)((buf + sz) - p),
				   pairs[i][0], len)) != NULL) {
			memcpy(p, pairs[i][1], len);
			p += len;
			count++;
		}
		if (g_verbose)
			printf("Patched %s -> %s (%d hit%s)\n",
			       pairs[i][0], pairs[i][1], count,
			       count == 1 ? "" : "s");
	}

	fo = fopen(dst, "wb");
	if (!fo) {
		perror("write copsdaemon");
		free(buf);
		return -1;
	}
	if ((long)fwrite(buf, 1, (size_t)sz, fo) != sz) {
		perror("fwrite copsdaemon");
		fclose(fo);
		free(buf);
		return -1;
	}
	fclose(fo);
	free(buf);
	return 0;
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
	if (nl < 0) {
		perror("netlink");
		return -1;
	}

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
	req.ifa.ifa_prefixlen = 0;
	req.ifa.ifa_index = ifindex;
	req.rta.rta_type = IFA_LOCAL;
	req.rta.rta_len = RTA_LENGTH(1);
	req.addr = PN_DEV_HOST;

	if (send(nl, &req, req.nlh.nlmsg_len, 0) < 0) {
		perror("netlink send");
		close(nl);
		return -1;
	}
	{
		uint8_t resp[256];

		(void)recv(nl, resp, sizeof(resp), 0);
	}
	close(nl);
	return 0;
}

static int isi_send(int fd, uint8_t res, const uint8_t *msg, int len)
{
	struct sockaddr_pn dst;

	memset(&dst, 0, sizeof(dst));
	dst.spn_family = AF_PHONET;
	dst.spn_dev = PN_DEV_MODEM;
	dst.spn_obj = 0x00;
	dst.spn_resource = res;
	return (int)sendto(fd, msg, (size_t)len, 0,
			   (const struct sockaddr *)&dst, sizeof(dst));
}

static int isi_wait_msg(int fd, uint8_t want_res, int want_tid, int want_msgid,
			uint8_t *out, int outmax, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int elapsed = 0;

	while (elapsed < timeout_ms && !g_stop) {
		int r = poll(&pfd, 1, 100);
		uint8_t buf[1024];
		struct sockaddr_pn from;
		socklen_t fl = sizeof(from);
		int n, cp;

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0) {
			elapsed += 100;
			continue;
		}
		memset(&from, 0, sizeof(from));
		n = (int)recvfrom(fd, buf, sizeof(buf), 0,
				  (struct sockaddr *)&from, &fl);
		if (n <= 0)
			continue;
		if (g_verbose) {
			char tag[96];

			snprintf(tag, sizeof(tag),
				 "  RX dev=0x%02x obj=0x%02x res=0x%02x",
				 from.spn_dev, from.spn_obj, from.spn_resource);
			hexdump(tag, buf, n);
		}
		if (want_res != 0 && from.spn_resource != want_res)
			continue;
		if (want_tid >= 0 && (n < 1 || buf[0] != (uint8_t)want_tid))
			continue;
		if (want_msgid >= 0 && (n < 2 || buf[1] != (uint8_t)want_msgid))
			continue;
		cp = n < outmax ? n : outmax;
		memcpy(out, buf, (size_t)cp);
		return cp;
	}
	return 0;
}

static void decode_net_reg(const uint8_t *rx, int n)
{
	int n_sb, pos = 4, s;

	if (n < 4)
		return;
	n_sb = rx[3];
	for (s = 0; s < n_sb && pos + 2 <= n; s++) {
		uint8_t sb_id = rx[pos];
		uint8_t sb_len = rx[pos + 1];

		if (sb_len < 2 || pos + sb_len > n)
			break;
		if (sb_id == 0x00 && sb_len >= 4) {
			uint8_t st = rx[pos + 2];
			const char *status_str = "OTHER";

			switch (st) {
			case 0x00: status_str = "HOME"; break;
			case 0x01: status_str = "ROAMING"; break;
			case 0x02: status_str = "NOSERV"; break;
			case 0x04: status_str = "NOT_SEARCHING"; break;
			case 0x06: status_str = "SEARCHING"; break;
			case 0x08: status_str = "POWER_OFF"; break;
			}
			printf("  reg: status=0x%02x (%s) mode=0x%02x\n",
			       st, status_str, rx[pos + 3]);
		} else if (sb_id == 0x09 && sb_len >= 12) {
			uint8_t b0 = rx[pos + 8], b1 = rx[pos + 9], b2 = rx[pos + 10];
			int mcc1 = b0 & 0xf, mcc2 = (b0 >> 4) & 0xf, mcc3 = b1 & 0xf;
			int mnc3 = (b1 >> 4) & 0xf, mnc1 = b2 & 0xf, mnc2 = (b2 >> 4) & 0xf;

			if (b0 != 0xff || b1 != 0xff || b2 != 0xff) {
				if (mnc3 == 0xf)
					printf("  cell: PLMN=%d%d%d-%d%d",
					       mcc1, mcc2, mcc3, mnc1, mnc2);
				else
					printf("  cell: PLMN=%d%d%d-%d%d%d",
					       mcc1, mcc2, mcc3, mnc1, mnc2, mnc3);
				if (sb_len >= 20)
					printf(" ps_sup=%u", rx[pos + 11]);
				printf("\n");
			}
		}
		pos += sb_len;
	}
	fflush(stdout);
}

static int parse_gpds_subblocks(const uint8_t *buf, int len, int start_off,
				int n_sb, char *ip_str, char *ip6_str,
				char *dns1_str, char *dns2_str)
{
	int pos = start_off;
	int found_ip = 0;
	int i;

	for (i = 0; i < n_sb && pos + 2 <= len; i++) {
		uint8_t sb_id = buf[pos];
		uint8_t sb_len = buf[pos + 1];

		if (sb_len < 2 || pos + sb_len > len)
			break;
		if (sb_id == GPDS_PDP_ADDRESS_INFO && sb_len >= 8) {
			uint8_t alen = buf[pos + 3];

			if (alen == 4 && pos + 8 <= len) {
				snprintf(ip_str, 64, "%u.%u.%u.%u",
					 buf[pos + 4], buf[pos + 5],
					 buf[pos + 6], buf[pos + 7]);
				found_ip = 1;
			} else if (alen == 16 && pos + 20 <= len) {
				inet_ntop(AF_INET6, buf + pos + 4, ip6_str, 64);
				found_ip = 1;
			}
		} else if (sb_id == GPDS_PDNS_ADDRESS_INFO && sb_len >= 8) {
			uint8_t alen = buf[pos + 3];

			if (alen == 4 && pos + 8 <= len)
				snprintf(dns1_str, 64, "%u.%u.%u.%u",
					 buf[pos + 4], buf[pos + 5],
					 buf[pos + 6], buf[pos + 7]);
			else if (alen == 16 && pos + 20 <= len)
				inet_ntop(AF_INET6, buf + pos + 4, dns1_str, 64);
		} else if (sb_id == GPDS_SDNS_ADDRESS_INFO && sb_len >= 8) {
			uint8_t alen = buf[pos + 3];

			if (alen == 4 && pos + 8 <= len)
				snprintf(dns2_str, 64, "%u.%u.%u.%u",
					 buf[pos + 4], buf[pos + 5],
					 buf[pos + 6], buf[pos + 7]);
			else if (alen == 16 && pos + 20 <= len)
				inet_ntop(AF_INET6, buf + pos + 4, dns2_str, 64);
		}
		pos += sb_len;
	}
	return found_ip;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage:\n"
		"  %s [options]\n"
		"  %s --patch-cops <src> <dst>\n"
		"\n"
		"options:\n"
		"  --apn <name>     APN name (plain ASCII, default: empty/network default)\n"
		"  --user <name>    PAP username (optional)\n"
		"  --pass <pass>    PAP password (optional)\n"
		"  --ipv6           request IPv6 PDP context (pdp_type=0x57)\n"
		"  --plmn <mccmnc>  manually register on 5-digit PLMN (e.g. 20815)\n"
		"  --env <file>     write IFNAME/IP/IP6/DNS1/DNS2 env file (default: /run/gprs.env)\n"
		"  --hold <sec>     exit after <sec> seconds (0 = stay up until SIGTERM/SIGINT)\n"
		"  -v, --verbose    log raw ISI frames\n",
		prog, prog);
}

int main(int argc, char **argv)
{
	const char *apn = "";
	const char *user = NULL;
	const char *pass = NULL;
	const char *want_plmn = NULL;
	const char *env_path = "/run/gprs.env";
	uint8_t pdp_type = 0x21; /* GPDS_PDP_TYPE_IPV4 */
	int hold_sec = 0;
	int i, fd, pfd, n;
	int pipe_hdl = 1, init_state = 0, encap = PNPIPE_ENCAP_IP, ifindex = 0;
	socklen_t ilen = sizeof(ifindex);
	struct sockaddr_pn sa, lpipe, rpipe;
	char ifname[IFNAMSIZ] = "";
	char ip_str[64] = "", ip6_str[64] = "";
	char dns1_str[64] = "", dns2_str[64] = "";
	uint8_t rx[1024];
	uint8_t cid = 0xFF;
	int registered = 0;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--patch-cops") == 0 && i + 2 < argc)
			return patch_copsdaemon(argv[i + 1], argv[i + 2]) < 0 ? 1 : 0;
		else if (strcmp(argv[i], "--apn") == 0 && i + 1 < argc)
			apn = argv[++i];
		else if (strcmp(argv[i], "--user") == 0 && i + 1 < argc)
			user = argv[++i];
		else if (strcmp(argv[i], "--pass") == 0 && i + 1 < argc)
			pass = argv[++i];
		else if (strcmp(argv[i], "--ipv6") == 0)
			pdp_type = 0x57;
		else if (strcmp(argv[i], "--plmn") == 0 && i + 1 < argc)
			want_plmn = argv[++i];
		else if (strcmp(argv[i], "--env") == 0 && i + 1 < argc)
			env_path = argv[++i];
		else if (strcmp(argv[i], "--hold") == 0 && i + 1 < argc)
			hold_sec = atoi(argv[++i]);
		else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0)
			g_verbose = 1;
		else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "unknown option: %s\n", argv[i]);
			usage(argv[0]);
			return 1;
		}
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	if (setup_shrm0_phonet() < 0)
		return 1;

	fd = socket(PF_PHONET, SOCK_DGRAM, PN_PROTO_PHONET);
	if (fd < 0) {
		perror("socket(PF_PHONET)");
		return 1;
	}
	memset(&sa, 0, sizeof(sa));
	sa.spn_family = AF_PHONET;
	sa.spn_dev = PN_DEV_HOST;
	if (bind(fd, (const struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("bind(PF_PHONET)");
		close(fd);
		return 1;
	}

	/* 1. Wait for modem ISA servers after COPS auth & query baseband */
	for (i = 0; i < 25 && !g_stop; i++) {
		uint8_t tid = g_tid++;
		uint8_t req[8] = { tid, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 };

		isi_send(fd, PN_MODEM_INFO, req, sizeof(req));
		n = isi_wait_msg(fd, PN_MODEM_INFO, tid, -1, rx, sizeof(rx), 2000);
		if (n > 8 && rx[1] != 0xF0) {
			int k;

			printf("baseband: ");
			for (k = 8; k < n; k++)
				putchar((rx[k] >= 32 && rx[k] < 127) ? rx[k] : ' ');
			printf("\n");
			fflush(stdout);
			break;
		}
		sleep(1);
	}
	if (i == 25 || g_stop) {
		fprintf(stderr, "modem ISA servers not reachable (is msa/copsdaemon running?)\n");
		close(fd);
		return 1;
	}

	/* 2. Power RF ON */
	{
		uint8_t tid = g_tid++;
		uint8_t req[4] = { tid, 0x03, 0x01, 0x00 };

		isi_send(fd, PN_MODEM_MCE, req, sizeof(req));
		isi_wait_msg(fd, PN_MODEM_MCE, tid, -1, rx, sizeof(rx), 5000);
	}

	/* 3. Wait for cellular registration */
	{
		int stuck = 0;

		for (i = 0; i < 35 && !g_stop; i++) {
			uint8_t tid = g_tid++;
			uint8_t req[4] = { tid, 0x00, 0x00, 0x00 };

			isi_send(fd, PN_MODEM_NETWORK, req, sizeof(req));
			n = isi_wait_msg(fd, PN_MODEM_NETWORK, tid, -1, rx, sizeof(rx), 2000);
			if (n >= 7 && rx[1] == 0x01) {
				decode_net_reg(rx, n);
				if (rx[4] == 0x00 && (rx[6] == 0x00 || rx[6] == 0x01)) {
					registered = 1;
					break;
				}
				if (rx[4] == 0x00 && (rx[6] == 0x04 || rx[6] == 0x09)) {
					if (++stuck == 6) {
						/* Kick automatic PLMN selection via NET_SET_REQ */
						uint8_t stid = g_tid++;
						uint8_t sreq[8] = {
							stid, 0x07, 0x00, 0x01,
							0x02, 0x04, 0x02, 0x00
						};

						printf("  re-triggering automatic PLMN search...\n");
						fflush(stdout);
						isi_send(fd, PN_MODEM_NETWORK, sreq, sizeof(sreq));
						isi_wait_msg(fd, PN_MODEM_NETWORK, stid, -1,
							     rx, sizeof(rx), 10000);
						stuck = 0;
					}
				} else {
					stuck = 0;
				}
			}
			sleep(2);
		}
	}
	if (!registered) {
		fprintf(stderr, "timed out waiting for cellular registration\n");
		close(fd);
		return 1;
	}

	if (want_plmn && strlen(want_plmn) == 5) {
		uint8_t b0 = (uint8_t)((want_plmn[0] - '0') | ((want_plmn[1] - '0') << 4));
		uint8_t b1 = (uint8_t)((want_plmn[2] - '0') | 0xF0);
		uint8_t b2 = (uint8_t)((want_plmn[3] - '0') | ((want_plmn[4] - '0') << 4));
		uint8_t tid = g_tid++;
		uint8_t req[16] = {
			tid, 0x07, 0x00, 0x02,
			0x02, 0x04, 0x01, 0x00,
			0x0C, 0x08, b0, b1, b2, 0x03, 0xFF, 0xFF
		};

		printf("manual PLMN selection: %s\n", want_plmn);
		isi_send(fd, PN_MODEM_NETWORK, req, sizeof(req));
		isi_wait_msg(fd, PN_MODEM_NETWORK, tid, -1, rx, sizeof(rx), 15000);
	}

	/* 4. Subscribe to PN_GPDS indications via PN_COMMGR */
	{
		uint8_t sub[8] = { 0x01, 0x12, 0x01, 0xFF, 0x00, 0x00, 0x00, PN_GPDS };

		if (isi_send(fd, PN_COMMGR, sub, sizeof(sub)) < 0) {
			perror("isi_send(PN_COMMGR)");
			close(fd);
			return 1;
		}
		usleep(200000);
	}

	/* 5. GPDS_CONTEXT_ID_CREATE_REQ */
	{
		uint8_t tid = g_tid++;
		uint8_t req[2] = { tid, GPDS_CONTEXT_ID_CREATE_REQ };

		isi_send(fd, PN_GPDS, req, sizeof(req));
		n = isi_wait_msg(fd, PN_GPDS, tid, GPDS_CONTEXT_ID_CREATE_RESP,
				 rx, sizeof(rx), 5000);
		if (n < 4 || rx[3] != 0x01) {
			fprintf(stderr, "GPDS_CONTEXT_ID_CREATE_REQ failed (n=%d)\n", n);
			close(fd);
			return 1;
		}
		cid = rx[2];
	}

	/* 6. Create & connect Phonet pipe and attach kernel gprs%d netdev */
	pfd = socket(PF_PHONET, SOCK_SEQPACKET, PN_PROTO_PIPE);
	if (pfd < 0) {
		perror("socket(PN_PROTO_PIPE)");
		close(fd);
		return 1;
	}
	memset(&lpipe, 0, sizeof(lpipe));
	lpipe.spn_family = AF_PHONET;
	lpipe.spn_dev = PN_DEV_HOST;
	lpipe.spn_obj = (uint8_t)pipe_hdl;
	lpipe.spn_resource = (uint8_t)pipe_hdl;
	if (bind(pfd, (const struct sockaddr *)&lpipe, sizeof(lpipe)) < 0 ||
	    setsockopt(pfd, SOL_PNPIPE, PNPIPE_HANDLE, &pipe_hdl, sizeof(pipe_hdl)) < 0 ||
	    setsockopt(pfd, SOL_PNPIPE, PNPIPE_INITSTATE, &init_state, sizeof(init_state)) < 0) {
		perror("pipe bind/setsockopt");
		close(pfd);
		close(fd);
		return 1;
	}
	memset(&rpipe, 0, sizeof(rpipe));
	rpipe.spn_family = AF_PHONET;
	rpipe.spn_obj = 0x30;
	rpipe.spn_dev = PN_DEV_MODEM;
	rpipe.spn_resource = PN_PIPE;
	if (connect(pfd, (const struct sockaddr *)&rpipe, sizeof(rpipe)) < 0 ||
	    setsockopt(pfd, SOL_PNPIPE, PNPIPE_ENCAP, &encap, sizeof(encap)) < 0 ||
	    getsockopt(pfd, SOL_PNPIPE, PNPIPE_IFINDEX, &ifindex, &ilen) < 0 ||
	    !if_indextoname((unsigned int)ifindex, ifname)) {
		perror("pipe connect/gprs attach");
		close(pfd);
		close(fd);
		return 1;
	}

	/* 7. GPDS_LL_CONFIGURE_REQ */
	{
		uint8_t tid = g_tid++;
		uint8_t req[5] = { tid, GPDS_LL_CONFIGURE_REQ, cid, (uint8_t)pipe_hdl, 0x02 };

		isi_send(fd, PN_GPDS, req, sizeof(req));
		n = isi_wait_msg(fd, PN_GPDS, tid, GPDS_LL_CONFIGURE_RESP,
				 rx, sizeof(rx), 5000);
		if (n < 4 || rx[3] != 0x01) {
			fprintf(stderr, "GPDS_LL_CONFIGURE_REQ failed (n=%d)\n", n);
			goto fail;
		}
	}

	/* 8. GPDS_CONTEXT_CONFIGURE_REQ (plain ASCII APN + DNS request + no compression) */
	{
		uint8_t req[256];
		uint8_t tid = g_tid++;
		size_t apn_len = strlen(apn);
		uint8_t apn_sb_len = (uint8_t)((apn_len + 6) & ~3);
		int pos = 8;

		if (apn_len > 100) {
			fprintf(stderr, "APN too long\n");
			goto fail;
		}
		memset(req, 0, sizeof(req));
		req[0] = tid;
		req[1] = GPDS_CONTEXT_CONFIGURE_REQ;
		req[2] = cid;
		req[3] = pdp_type;
		req[4] = 0x00; /* GPDS_CONT_TYPE_NORMAL */
		req[5] = 0x00; /* primary_cid */
		req[6] = 0xFF; /* filler */
		req[7] = 0x03; /* 3 subblocks */

		req[pos + 0] = GPDS_APN_INFO;
		req[pos + 1] = apn_sb_len;
		req[pos + 2] = (uint8_t)apn_len;
		if (apn_len > 0)
			memcpy(req + pos + 3, apn, apn_len);
		pos += apn_sb_len;

		req[pos + 0] = GPDS_DNS_ADDRESS_REQ_INFO;
		req[pos + 1] = 0x04;
		pos += 4;

		req[pos + 0] = GPDS_COMP_INFO;
		req[pos + 1] = 0x04;
		req[pos + 2] = 0xFF;
		req[pos + 3] = 0xFF;
		pos += 4;

		isi_send(fd, PN_GPDS, req, pos);
		n = isi_wait_msg(fd, PN_GPDS, tid, GPDS_CONTEXT_CONFIGURE_RESP,
				 rx, sizeof(rx), 5000);
		if (n < 4 || rx[3] != 0x01) {
			fprintf(stderr, "GPDS_CONTEXT_CONFIGURE_REQ failed (n=%d)\n", n);
			goto fail;
		}
	}

	/* 8b. Optional PAP auth (GPDS_CONTEXT_AUTH_REQ) */
	if (user && pass) {
		uint8_t req[256];
		uint8_t tid = g_tid++;
		size_t ulen = strlen(user), plen = strlen(pass);
		uint8_t usb_len = (uint8_t)((ulen + 6) & ~3);
		uint8_t psb_len = (uint8_t)((plen + 6) & ~3);
		int pos = 4;

		if (ulen > 53 || plen > 53) {
			fprintf(stderr, "PAP username/password too long\n");
			goto fail;
		}
		memset(req, 0, sizeof(req));
		req[0] = tid;
		req[1] = GPDS_CONTEXT_AUTH_REQ;
		req[2] = cid;
		req[3] = 2;
		req[pos + 0] = GPDS_USER_NAME_INFO;
		req[pos + 1] = usb_len;
		req[pos + 2] = (uint8_t)ulen;
		memcpy(req + pos + 3, user, ulen);
		pos += usb_len;
		req[pos + 0] = GPDS_PASSWORD_INFO;
		req[pos + 1] = psb_len;
		req[pos + 2] = (uint8_t)plen;
		memcpy(req + pos + 3, pass, plen);
		pos += psb_len;

		isi_send(fd, PN_GPDS, req, pos);
		isi_wait_msg(fd, PN_GPDS, tid, GPDS_CONTEXT_AUTH_RESP,
			     rx, sizeof(rx), 5000);
	}

	/* 9. GPDS_CONTEXT_ACTIVATE_REQ */
	{
		uint8_t req[24];
		uint8_t tid = g_tid++;
		struct pollfd pf = { .fd = fd, .events = POLLIN };
		int activated = 0, elapsed = 0;

		memset(req, 0, sizeof(req));
		req[0] = tid;
		req[1] = GPDS_CONTEXT_ACTIVATE_REQ;
		req[2] = cid;
		req[3] = 0x01;
		req[4] = GPDS_PDP_ADDRESS_INFO;
		req[5] = 20;
		req[6] = 0xFF;
		req[7] = (pdp_type == 0x57) ? 0x10 : 0x04;

		isi_send(fd, PN_GPDS, req, sizeof(req));

		while (elapsed < 25000 && !g_stop) {
			int r = poll(&pf, 1, 200);
			struct sockaddr_pn from;
			socklen_t fl = sizeof(from);

			if (r < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (r == 0) {
				elapsed += 200;
				continue;
			}
			memset(&from, 0, sizeof(from));
			n = (int)recvfrom(fd, rx, sizeof(rx), 0,
					  (struct sockaddr *)&from, &fl);
			if (n < 4 || from.spn_resource != PN_GPDS)
				continue;
			if (rx[1] == GPDS_CONTEXT_ACTIVATE_RESP) {
				if (rx[3] != 0x01) {
					fprintf(stderr,
						"PDP activate rejected (status=0x%02x cause=0x%02x)\n",
						rx[3], n > 4 ? rx[4] : 0xff);
					goto fail;
				}
				if (n > 8 && rx[7] > 0 &&
				    parse_gpds_subblocks(rx, n, 8, rx[7],
							 ip_str, ip6_str,
							 dns1_str, dns2_str)) {
					activated = 1;
					/* Grab following ACTIVATE_IND (0x0A) carrying DNS servers */
					if (!dns1_str[0]) {
						uint8_t ind[1024];
						int in = isi_wait_msg(fd, PN_GPDS, -1,
								      GPDS_CONTEXT_ACTIVATE_IND,
								      ind, sizeof(ind), 1500);
						if (in > 4 && ind[3] > 0)
							parse_gpds_subblocks(ind, in, 4, ind[3],
									     ip_str, ip6_str,
									     dns1_str, dns2_str);
					}
					break;
				}
			} else if (rx[1] == GPDS_CONTEXT_ACTIVATE_IND) {
				if (n > 4 && rx[3] > 0 &&
				    parse_gpds_subblocks(rx, n, 4, rx[3],
							 ip_str, ip6_str,
							 dns1_str, dns2_str)) {
					activated = 1;
					break;
				}
			} else if (rx[1] == GPDS_CONTEXT_ACTIVATE_FAIL_IND ||
				   rx[1] == GPDS_CONTEXT_ACTIVATE_FAIL_IND2) {
				fprintf(stderr, "PDP activation failed (msg 0x%02x)\n", rx[1]);
				goto fail;
			}
		}
		if (!activated) {
			fprintf(stderr, "timed out waiting for PDP activation\n");
			goto fail;
		}
	}

	/* 10. Enable Phonet pipe */
	{
		int dummy = 0;
		struct pollfd pp = { .fd = pfd, .events = POLLOUT };
		int r;

		if (ioctl(pfd, SIOCPNENABLEPIPE, &dummy) < 0) {
			perror("ioctl(SIOCPNENABLEPIPE)");
			goto fail;
		}
		r = poll(&pp, 1, 5000);
		if (r <= 0 || !(pp.revents & POLLOUT)) {
			fprintf(stderr, "pipe enable timed out\n");
			goto fail;
		}
	}

	printf("GPRS_READY IFNAME=%s IP=%s IP6=%s DNS1=%s DNS2=%s\n",
	       ifname, ip_str, ip6_str, dns1_str, dns2_str);
	fflush(stdout);

	if (env_path && env_path[0]) {
		FILE *f = fopen(env_path, "w");

		if (f) {
			fprintf(f, "IFNAME=%s\nIP=%s\nIP6=%s\nDNS1=%s\nDNS2=%s\n",
				ifname, ip_str, ip6_str, dns1_str, dns2_str);
			fclose(f);
		}
	}

	/* Keep pipe fd open (closing it detaches gprs0) until signal or timeout */
	if (hold_sec > 0) {
		for (i = 0; i < hold_sec && !g_stop; i++)
			sleep(1);
	} else {
		while (!g_stop)
			pause();
	}

	/* Clean PDP teardown */
	{
		uint8_t tid = g_tid++;
		uint8_t req[3] = { tid, GPDS_CONTEXT_DEACTIVATE_REQ, cid };

		isi_send(fd, PN_GPDS, req, sizeof(req));
		isi_wait_msg(fd, PN_GPDS, tid, GPDS_CONTEXT_DEACTIVATE_RESP,
			     rx, sizeof(rx), 2000);
	}
	if (env_path && env_path[0])
		unlink(env_path);
	close(pfd);
	close(fd);
	return 0;

fail:
	close(pfd);
	close(fd);
	return 1;
}
