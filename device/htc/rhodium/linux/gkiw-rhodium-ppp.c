// SPDX-License-Identifier: GPL-2.0-only
/*
 * Standalone minimal PPP (LCP + PAP + IPCP) client for HTC Touch Pro2 (Rhodium)
 * over Qualcomm MSM7200A SMD rpmsg_tty using the mainline Linux kernel PPP
 * subsystem (N_PPP async HDLC line discipline + /dev/ppp).
 *
 * HTC WinCE MSM7200A AMSS splits AT control and PPP data across two SMD channels:
 *   - Control channel "DS"    (/dev/ttyRPMSG0, 8 KiB): AT+CGDCONT / AT+CGDATA="PPP",1
 *   - Data channel    "DATA1" (/dev/ttyRPMSG3, 32 KiB): RFC 1662 async HDLC PPP
 *
 * Usage:
 *   gkiw-rhodium-ppp [-c /dev/ttyRPMSG0] [-d /dev/ttyRPMSG3] [-a plus] [-u user] [-p pass] [-n] [-v]
 */

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if.h>
#include <linux/ppp-ioctl.h>
#include <linux/ppp_defs.h>
#include <linux/route.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef N_PPP
#define N_PPP 3
#endif

/* Control protocol codes (RFC 1661 / RFC 1332) */
#define CP_CONFREQ	1
#define CP_CONFACK	2
#define CP_CONFNAK	3
#define CP_CONFREJ	4
#define CP_TERMREQ	5
#define CP_TERMACK	6
#define CP_CODEREJ	7
#define CP_PROTOREJ	8
#define CP_ECHOREQ	9
#define CP_ECHOREP	10

/* PAP codes (RFC 1334) */
#define PAP_AUTHREQ	1
#define PAP_AUTHACK	2
#define PAP_AUTHNAK	3

/* LCP options */
#define LCP_OPT_MRU	1
#define LCP_OPT_ACCM	2
#define LCP_OPT_AUTH	3
#define LCP_OPT_MAGIC	5
#define LCP_OPT_PFC	7
#define LCP_OPT_ACFC	8

/* IPCP options */
#define IPCP_OPT_COMP	2
#define IPCP_OPT_ADDR	3
#define IPCP_OPT_DNS1	129
#define IPCP_OPT_DNS2	131

static volatile sig_atomic_t g_stop;
static bool g_verbose;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xff);
}

static uint16_t get_be16(const uint8_t *p)
{
	return ((uint16_t)p[0] << 8) | p[1];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)(v & 0xff);
}

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

static void dump_frame(const char *dir, const uint8_t *buf, size_t len)
{
	if (!g_verbose)
		return;
	fprintf(stderr, "ppp %s (%zu B):", dir, len);
	for (size_t i = 0; i < len && i < 64; i++)
		fprintf(stderr, " %02x", buf[i]);
	if (len > 64)
		fprintf(stderr, " ...");
	fprintf(stderr, "\n");
}

static int at_send_ex(int fd, const char *cmd, char *out, size_t out_sz,
		      int timeout_ms, bool is_dial)
{
	char tx[512];
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	size_t total = 0;
	int tmo = timeout_ms;

	/* Drain any stale unsolicited responses */
	while (poll(&pfd, 1, 50) > 0) {
		char junk[256];
		if (read(fd, junk, sizeof(junk)) <= 0)
			break;
	}

	snprintf(tx, sizeof(tx), "%s\r", cmd);
	if (write(fd, tx, strlen(tx)) < 0)
		return -errno;

	out[0] = '\0';
	while (total + 1 < out_sz) {
		int pr = poll(&pfd, 1, tmo);
		if (pr <= 0)
			break;
		ssize_t n = read(fd, out + total, out_sz - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
		out[total] = '\0';
		if (strstr(out, "\r\nOK\r\n") || strstr(out, "\r\nERROR\r\n") ||
		    strstr(out, "+CME ERROR:"))
			break;
		if (is_dial && (strstr(out, "CONNECT") ||
				strstr(out, "NO CARRIER")))
			break;
		if (total >= 2 && (strcmp(out, "0\r") == 0 ||
				   strstr(out, "\r\n0\r") != NULL))
			break;
		tmo = is_dial ? 2000 : 500;
	}
	return (int)total;
}

static int at_send(int fd, const char *cmd, char *out, size_t out_sz,
		   int timeout_ms)
{
	return at_send_ex(fd, cmd, out, out_sz, timeout_ms, false);
}

static int modem_dial_ppp(int tty_fd, const char *apn, const char *user,
			  const char *pass)
{
	char resp[1024];
	char cmd[256];
	int n;

	n = at_send(tty_fd, "AT", resp, sizeof(resp), 1000);
	if (n <= 0) {
		fprintf(stderr,
			"gkiw-rhodium-ppp: no AT response (port may already be in PPP CONNECT mode), continuing to LCP\n");
		return 0;
	}

	at_send(tty_fd, "ATE0", resp, sizeof(resp), 1000);
	at_send(tty_fd, "ATV1", resp, sizeof(resp), 1000);

	at_send(tty_fd, "AT+CPIN?", resp, sizeof(resp), 1500);
	if (!strstr(resp, "READY")) {
		fprintf(stderr, "gkiw-rhodium-ppp: SIM not ready: %s\n", resp);
		return -EIO;
	}

	at_send(tty_fd, "AT+CSQ", resp, sizeof(resp), 1500);
	fprintf(stderr, "gkiw-rhodium-ppp: CSQ: %s", resp);

	at_send(tty_fd, "AT+COPS?", resp, sizeof(resp), 1500);
	fprintf(stderr, "gkiw-rhodium-ppp: COPS: %s", resp);

	at_send(tty_fd, "AT+CGREG?", resp, sizeof(resp), 1500);
	fprintf(stderr, "gkiw-rhodium-ppp: CGREG: %s", resp);

	at_send(tty_fd, "AT+CGATT?", resp, sizeof(resp), 1500);
	if (!strstr(resp, "+CGATT: 1")) {
		fprintf(stderr, "gkiw-rhodium-ppp: attaching PS...\n");
		at_send(tty_fd, "AT+CGATT=1", resp, sizeof(resp), 10000);
	}

	/* Ensure CID 1 is inactive before configuring APN and entering PPP */
	at_send(tty_fd, "AT+CGACT=0,1", resp, sizeof(resp), 3000);

	snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
	at_send(tty_fd, cmd, resp, sizeof(resp), 2000);
	if (!strstr(resp, "OK")) {
		fprintf(stderr, "gkiw-rhodium-ppp: CGDCONT failed: %s\n", resp);
		return -EIO;
	}

	if (user && user[0]) {
		snprintf(cmd, sizeof(cmd), "AT$QCPDPP=1,1,\"%s\",\"%s\"",
			 pass ? pass : "", user);
		at_send(tty_fd, cmd, resp, sizeof(resp), 2000);
	}

	fprintf(stderr, "gkiw-rhodium-ppp: entering PPP data mode (APN=%s)...\n",
		apn);
	at_send_ex(tty_fd, "AT+CGDATA=\"PPP\",1", resp, sizeof(resp), 15000, true);
	if (!strstr(resp, "CONNECT")) {
		fprintf(stderr,
			"gkiw-rhodium-ppp: CGDATA returned (%s), trying ATD*99***1#...\n",
			resp);
		at_send_ex(tty_fd, "ATD*99***1#", resp, sizeof(resp), 15000, true);
	}
	if (!strstr(resp, "CONNECT")) {
		fprintf(stderr, "gkiw-rhodium-ppp: dial failed: %s\n", resp);
		return -ECONNREFUSED;
	}

	fprintf(stderr, "gkiw-rhodium-ppp: modem CONNECT\n");
	return 0;
}

static int ppp_send(int fd, uint16_t proto, const uint8_t *payload, size_t len)
{
	uint8_t buf[1600];

	if (len + 2 > sizeof(buf))
		return -EMSGSIZE;
	put_be16(buf, proto);
	memcpy(buf + 2, payload, len);
	dump_frame("TX", buf, len + 2);
	ssize_t n = write(fd, buf, len + 2);
	return n == (ssize_t)(len + 2) ? 0 : -errno;
}

static int ppp_send_cp(int fd, uint16_t proto, uint8_t code, uint8_t id,
		       const uint8_t *opts, size_t opts_len)
{
	uint8_t pkt[1500];
	size_t total = 4 + opts_len;

	if (total > sizeof(pkt))
		return -EMSGSIZE;
	pkt[0] = code;
	pkt[1] = id;
	put_be16(pkt + 2, (uint16_t)total);
	if (opts_len)
		memcpy(pkt + 4, opts, opts_len);
	return ppp_send(fd, proto, pkt, total);
}

static int configure_netif(const char *ifname, uint32_t local_ip_be,
			   uint32_t peer_ip_be, int mtu, bool set_default_route,
			   uint32_t dns1_be, uint32_t dns2_be)
{
	struct ifreq ifr;
	struct sockaddr_in *sin;
	int sock;
	char ip_s[INET_ADDRSTRLEN], peer_s[INET_ADDRSTRLEN];
	char dns1_s[INET_ADDRSTRLEN], dns2_s[INET_ADDRSTRLEN];
	struct in_addr a;

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		return -errno;

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);

	/* Local IP */
	sin = (struct sockaddr_in *)&ifr.ifr_addr;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = local_ip_be;
	if (ioctl(sock, SIOCSIFADDR, &ifr) < 0) {
		perror("SIOCSIFADDR");
		close(sock);
		return -errno;
	}

	/* Peer IP (fallback 10.64.64.64 if GGSN gave 0.0.0.0) */
	if (peer_ip_be == 0)
		peer_ip_be = htonl(0x0a404040U);
	sin = (struct sockaddr_in *)&ifr.ifr_dstaddr;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = peer_ip_be;
	if (ioctl(sock, SIOCSIFDSTADDR, &ifr) < 0) {
		perror("SIOCSIFDSTADDR");
		close(sock);
		return -errno;
	}

	/* Netmask 255.255.255.255 */
	sin = (struct sockaddr_in *)&ifr.ifr_netmask;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(0xffffffffU);
	if (ioctl(sock, SIOCSIFNETMASK, &ifr) < 0)
		perror("SIOCSIFNETMASK");

	/* MTU */
	ifr.ifr_mtu = mtu;
	if (ioctl(sock, SIOCSIFMTU, &ifr) < 0)
		perror("SIOCSIFMTU");

	/* Bring interface UP */
	if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0) {
		ifr.ifr_flags |= IFF_UP | IFF_RUNNING | IFF_POINTOPOINT;
		if (ioctl(sock, SIOCSIFFLAGS, &ifr) < 0)
			perror("SIOCSIFFLAGS");
	}

	/* Default route over ppp0 */
	if (set_default_route) {
		struct rtentry rt;

		memset(&rt, 0, sizeof(rt));
		((struct sockaddr_in *)&rt.rt_dst)->sin_family = AF_INET;
		((struct sockaddr_in *)&rt.rt_genmask)->sin_family = AF_INET;
		((struct sockaddr_in *)&rt.rt_gateway)->sin_family = AF_INET;
		rt.rt_flags = RTF_UP;
		rt.rt_dev = (char *)ifname;
		if (ioctl(sock, SIOCADDRT, &rt) < 0 && errno != EEXIST)
			perror("SIOCADDRT default");
	}

	close(sock);

	/* Write /etc/resolv.conf */
	if (dns1_be || dns2_be) {
		mkdir("/etc", 0755);
		FILE *f = fopen("/etc/resolv.conf", "w");
		if (f) {
			if (dns1_be) {
				a.s_addr = dns1_be;
				fprintf(f, "nameserver %s\n", inet_ntoa(a));
			}
			if (dns2_be && dns2_be != dns1_be) {
				a.s_addr = dns2_be;
				fprintf(f, "nameserver %s\n", inet_ntoa(a));
			}
			fclose(f);
		}
	}

	a.s_addr = local_ip_be;
	strncpy(ip_s, inet_ntoa(a), sizeof(ip_s));
	a.s_addr = peer_ip_be;
	strncpy(peer_s, inet_ntoa(a), sizeof(peer_s));
	a.s_addr = dns1_be;
	strncpy(dns1_s, inet_ntoa(a), sizeof(dns1_s));
	a.s_addr = dns2_be;
	strncpy(dns2_s, inet_ntoa(a), sizeof(dns2_s));

	printf("gkiw-rhodium-ppp: %s UP local=%s peer=%s mtu=%d dns1=%s dns2=%s\n",
	       ifname, ip_s, peer_s, mtu, dns1_s, dns2_s);
	fflush(stdout);
	return 0;
}

static int find_smd_tty(const char *channel_name, char *out, size_t out_sz)
{
	DIR *dir = opendir("/sys/class/tty");
	struct dirent *de;

	if (!dir)
		return -ENOENT;
	while ((de = readdir(dir)) != NULL) {
		char path[256], name[64];
		FILE *f;

		if (strncmp(de->d_name, "ttyRPMSG", 8) != 0)
			continue;
		snprintf(path, sizeof(path),
			 "/sys/class/tty/%s/device/smd_channel", de->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f)) {
			name[strcspn(name, "\r\n")] = '\0';
			if (strcmp(name, channel_name) == 0) {
				fclose(f);
				closedir(dir);
				snprintf(out, out_sz, "/dev/%s", de->d_name);
				return 0;
			}
		}
		fclose(f);
	}
	closedir(dir);
	return -ENOENT;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-c ctrldev] [-d datadev] [-a apn] [-u user] [-p pass] [-m mtu] [-n] [-v]\n"
		"  -c <dev>   SMD AT control device (default: auto DS /dev/ttyRPMSG0)\n"
		"  -d <dev>   SMD PPP data device   (default: auto DATA1 /dev/ttyRPMSG3)\n"
		"  -a <apn>   3GPP APN (default: plus)\n"
		"  -u <user>  PAP username (optional)\n"
		"  -p <pass>  PAP password (optional)\n"
		"  -m <mtu>   Interface MTU (default: 1500)\n"
		"  -n         Do not add default route\n"
		"  -v         Verbose PPP control frame trace\n",
		prog);
}

int main(int argc, char **argv)
{
	char ctrl_buf[64] = "/dev/ttyRPMSG0";
	char data_buf[64] = "/dev/ttyRPMSG3";
	const char *ctrl_dev = NULL;
	const char *data_dev = NULL;
	const char *apn = "plus";
	const char *user = "";
	const char *pass = "";
	int mtu = 1500;
	bool set_default_route = true;
	int opt;

	while ((opt = getopt(argc, argv, "c:d:a:u:p:m:nvh")) != -1) {
		switch (opt) {
		case 'c': ctrl_dev = optarg; break;
		case 'd': data_dev = optarg; break;
		case 'a': apn = optarg; break;
		case 'u': user = optarg; break;
		case 'p': pass = optarg; break;
		case 'm': mtu = atoi(optarg); break;
		case 'n': set_default_route = false; break;
		case 'v': g_verbose = true; break;
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}

	if (!ctrl_dev) {
		find_smd_tty("DS", ctrl_buf, sizeof(ctrl_buf));
		ctrl_dev = ctrl_buf;
	}
	if (!data_dev) {
		find_smd_tty("DATA1", data_buf, sizeof(data_buf));
		data_dev = data_buf;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);

	int ctrl_fd = open(ctrl_dev, O_RDWR | O_NOCTTY);
	if (ctrl_fd < 0) {
		perror(ctrl_dev);
		return 1;
	}

	struct termios tio;
	if (tcgetattr(ctrl_fd, &tio) == 0) {
		cfmakeraw(&tio);
		tio.c_cflag |= CLOCAL | CREAD;
		tcsetattr(ctrl_fd, TCSANOW, &tio);
	}

	int tty_fd = (strcmp(ctrl_dev, data_dev) == 0) ?
		     ctrl_fd : open(data_dev, O_RDWR | O_NOCTTY);
	if (tty_fd < 0) {
		perror(data_dev);
		close(ctrl_fd);
		return 1;
	}
	if (tty_fd != ctrl_fd && tcgetattr(tty_fd, &tio) == 0) {
		cfmakeraw(&tio);
		tio.c_cflag |= CLOCAL | CREAD;
		tcsetattr(tty_fd, TCSANOW, &tio);
	}

	/* Flush any stale bytes from previous PPP session on DATA1 */
	if (tty_fd != ctrl_fd) {
		struct pollfd dpfd = { .fd = tty_fd, .events = POLLIN };
		uint8_t junk[512];
		while (poll(&dpfd, 1, 20) > 0) {
			if (read(tty_fd, junk, sizeof(junk)) <= 0)
				break;
		}
	}

	if (modem_dial_ppp(ctrl_fd, apn, user, pass) < 0) {
		if (tty_fd != ctrl_fd)
			close(tty_fd);
		close(ctrl_fd);
		return 1;
	}

	/* Switch DATA1 TTY into kernel async PPP line discipline (ppp_async) */
	int ldisc = N_PPP;
	if (ioctl(tty_fd, TIOCSETD, &ldisc) < 0) {
		perror("TIOCSETD(N_PPP)");
		if (tty_fd != ctrl_fd)
			close(tty_fd);
		close(ctrl_fd);
		return 1;
	}

	int chindex = -1;
	if (ioctl(tty_fd, PPPIOCGCHAN, &chindex) < 0) {
		perror("PPPIOCGCHAN");
		close(tty_fd);
		return 1;
	}

	int chan_fd = open("/dev/ppp", O_RDWR);
	if (chan_fd < 0) {
		perror("/dev/ppp (chan)");
		close(tty_fd);
		return 1;
	}
	if (ioctl(chan_fd, PPPIOCATTCHAN, &chindex) < 0) {
		perror("PPPIOCATTCHAN");
		close(chan_fd);
		close(tty_fd);
		return 1;
	}

	/* Initial RFC 1662 async map: escape 0x00..0x1f until LCP negotiates */
	uint32_t accm = 0xffffffffU;
	uint32_t xaccm[8] = { 0xffffffffU, 0, 0, 0x60000000U, 0, 0, 0, 0 };
	ioctl(chan_fd, PPPIOCSASYNCMAP, &accm);
	ioctl(chan_fd, PPPIOCSXASYNCMAP, xaccm);
	ioctl(chan_fd, PPPIOCSMRU, &mtu);

	int unit_fd = open("/dev/ppp", O_RDWR);
	if (unit_fd < 0) {
		perror("/dev/ppp (unit)");
		close(chan_fd);
		close(tty_fd);
		return 1;
	}

	int ifunit = -1;
	if (ioctl(unit_fd, PPPIOCNEWUNIT, &ifunit) < 0) {
		perror("PPPIOCNEWUNIT");
		close(unit_fd);
		close(chan_fd);
		close(tty_fd);
		return 1;
	}

	if (ioctl(chan_fd, PPPIOCCONNECT, &ifunit) < 0) {
		perror("PPPIOCCONNECT");
		close(unit_fd);
		close(chan_fd);
		close(tty_fd);
		return 1;
	}

	char ifname[IFNAMSIZ];
	snprintf(ifname, sizeof(ifname), "ppp%d", ifunit);
	fprintf(stderr, "gkiw-rhodium-ppp: attached %s (chan %d) -> %s (ctrl %s)\n",
		data_dev, chindex, ifname, ctrl_dev);

	/* Protocol state machine */
	srand((unsigned int)(time(NULL) ^ getpid()));
	uint32_t our_magic = ((uint32_t)rand() << 16) ^ (uint32_t)rand() ^ 0x52484f44U;
	if (!our_magic)
		our_magic = 0x12345678U;

	bool lcp_req_accm = true, lcp_req_magic = true;
	bool lcp_req_pfc = true, lcp_req_acfc = true;
	bool lcp_local_ack = false, lcp_peer_ack = false;
	bool lcp_opened = false;
	uint32_t peer_accm = 0xffffffffU;
	bool peer_pfc = false, peer_acfc = false;
	bool need_pap = false, pap_done = false;

	bool ipcp_req_dns1 = true, ipcp_req_dns2 = true;
	bool ipcp_local_ack = false, ipcp_peer_ack = false;
	bool ipcp_opened = false;
	uint32_t local_ip = 0, peer_ip = 0, dns1 = 0, dns2 = 0;

	uint8_t lcp_id = 1, pap_id = 1, ipcp_id = 1;
	uint64_t next_tx = 0;
	int lcp_tries = 0, ipcp_tries = 0;

	while (!g_stop) {
		uint64_t t = now_ms();

		/* Periodic retransmit for active negotiation phase */
		if (!lcp_opened && t >= next_tx) {
			if (!lcp_local_ack) {
				uint8_t opts[32];
				size_t olen = 0;

				if (lcp_req_accm) {
					opts[olen++] = LCP_OPT_ACCM;
					opts[olen++] = 6;
					put_be32(opts + olen, 0x00000000U);
					olen += 4;
				}
				if (lcp_req_magic) {
					opts[olen++] = LCP_OPT_MAGIC;
					opts[olen++] = 6;
					put_be32(opts + olen, our_magic);
					olen += 4;
				}
				if (lcp_req_pfc) {
					opts[olen++] = LCP_OPT_PFC;
					opts[olen++] = 2;
				}
				if (lcp_req_acfc) {
					opts[olen++] = LCP_OPT_ACFC;
					opts[olen++] = 2;
				}
				lcp_id++;
				fprintf(stderr,
					"gkiw-rhodium-ppp: TX LCP ConfReq id=%u\n",
					lcp_id);
				ppp_send_cp(chan_fd, PPP_LCP, CP_CONFREQ,
					    lcp_id, opts, olen);
				lcp_tries++;
			}
			next_tx = t + 2000;
			if (lcp_tries > 15) {
				fprintf(stderr, "gkiw-rhodium-ppp: LCP timeout\n");
				break;
			}
		} else if (lcp_opened && need_pap && !pap_done && t >= next_tx) {
			uint8_t payload[256];
			size_t ulen = strlen(user);
			size_t plen = strlen(pass);
			size_t off = 0;

			if (ulen > 100) ulen = 100;
			if (plen > 100) plen = 100;
			payload[off++] = (uint8_t)ulen;
			memcpy(payload + off, user, ulen);
			off += ulen;
			payload[off++] = (uint8_t)plen;
			memcpy(payload + off, pass, plen);
			off += plen;
			pap_id++;
			fprintf(stderr, "gkiw-rhodium-ppp: TX PAP AuthReq id=%u\n",
				pap_id);
			ppp_send_cp(chan_fd, PPP_PAP, PAP_AUTHREQ, pap_id,
				    payload, off);
			next_tx = t + 2000;
		} else if (lcp_opened && (!need_pap || pap_done) &&
			   !ipcp_opened && t >= next_tx) {
			if (!ipcp_local_ack) {
				uint8_t opts[32];
				size_t olen = 0;

				opts[olen++] = IPCP_OPT_ADDR;
				opts[olen++] = 6;
				put_be32(opts + olen, ntohl(local_ip));
				olen += 4;
				if (ipcp_req_dns1) {
					opts[olen++] = IPCP_OPT_DNS1;
					opts[olen++] = 6;
					put_be32(opts + olen, ntohl(dns1));
					olen += 4;
				}
				if (ipcp_req_dns2) {
					opts[olen++] = IPCP_OPT_DNS2;
					opts[olen++] = 6;
					put_be32(opts + olen, ntohl(dns2));
					olen += 4;
				}
				ipcp_id++;
				fprintf(stderr,
					"gkiw-rhodium-ppp: TX IPCP ConfReq id=%u\n",
					ipcp_id);
				ppp_send_cp(unit_fd, PPP_IPCP, CP_CONFREQ,
					    ipcp_id, opts, olen);
				ipcp_tries++;
			}
			next_tx = t + 2000;
			if (ipcp_tries > 20) {
				fprintf(stderr, "gkiw-rhodium-ppp: IPCP timeout\n");
				break;
			}
		}

		struct pollfd pfds[2] = {
			{ .fd = chan_fd, .events = POLLIN },
			{ .fd = unit_fd, .events = POLLIN },
		};
		int pr = poll(pfds, 2, 500);
		if (pr <= 0)
			continue;

		int rfd = (pfds[0].revents & POLLIN) ? chan_fd :
			  (pfds[1].revents & POLLIN) ? unit_fd : -1;
		if (rfd < 0)
			continue;

		uint8_t frame[1600];
		ssize_t flen = read(rfd, frame, sizeof(frame));
		if (flen < 2) {
			if (flen < 0 && errno == EINTR)
				continue;
			break;
		}
		dump_frame("RX", frame, (size_t)flen);

		uint16_t proto = get_be16(frame);
		const uint8_t *p = frame + 2;
		size_t plen = (size_t)flen - 2;

		if (plen < 4)
			continue;
		uint8_t code = p[0];
		uint8_t id = p[1];
		uint16_t cplen = get_be16(p + 2);
		if (cplen < 4 || cplen > plen)
			continue;
		const uint8_t *opts = p + 4;
		size_t olen = cplen - 4;

		/* --- LCP (0xc021) --- */
		if (proto == PPP_LCP) {
			if (code == CP_CONFREQ) {
				uint8_t rej[256], nak[256];
				size_t rlen = 0, nlen = 0;
				size_t pos = 0;
				uint32_t req_accm = 0xffffffffU;
				bool req_pfc = false, req_acfc = false;
				bool req_pap = false;

				while (pos + 2 <= olen) {
					uint8_t otype = opts[pos];
					uint8_t ol = opts[pos + 1];
					if (ol < 2 || pos + ol > olen)
						break;
					if (otype == LCP_OPT_MRU && ol == 4) {
						/* accept */
					} else if (otype == LCP_OPT_ACCM && ol == 6) {
						req_accm = get_be32(opts + pos + 2);
					} else if (otype == LCP_OPT_AUTH && ol >= 4) {
						uint16_t ap = get_be16(opts + pos + 2);
						if (ap == PPP_PAP) {
							req_pap = true;
						} else {
							/* Request PAP instead of CHAP/EAP */
							nak[nlen++] = LCP_OPT_AUTH;
							nak[nlen++] = 4;
							put_be16(nak + nlen, PPP_PAP);
							nlen += 2;
						}
					} else if (otype == LCP_OPT_MAGIC && ol == 6) {
						/* accept */
					} else if (otype == LCP_OPT_PFC && ol == 2) {
						req_pfc = true;
					} else if (otype == LCP_OPT_ACFC && ol == 2) {
						req_acfc = true;
					} else {
						if (rlen + ol <= sizeof(rej)) {
							memcpy(rej + rlen,
							       opts + pos, ol);
							rlen += ol;
						}
					}
					pos += ol;
				}

				if (rlen > 0) {
					fprintf(stderr,
						"gkiw-rhodium-ppp: TX LCP ConfRej id=%u\n",
						id);
					ppp_send_cp(chan_fd, PPP_LCP,
						    CP_CONFREJ, id, rej, rlen);
				} else if (nlen > 0) {
					fprintf(stderr,
						"gkiw-rhodium-ppp: TX LCP ConfNak (PAP) id=%u\n",
						id);
					ppp_send_cp(chan_fd, PPP_LCP,
						    CP_CONFNAK, id, nak, nlen);
				} else {
					peer_accm = req_accm;
					peer_pfc = req_pfc;
					peer_acfc = req_acfc;
					need_pap = req_pap;
					lcp_peer_ack = true;
					fprintf(stderr,
						"gkiw-rhodium-ppp: TX LCP ConfAck id=%u (accm=0x%08x pap=%d)\n",
						id, peer_accm, need_pap);
					ppp_send_cp(chan_fd, PPP_LCP,
						    CP_CONFACK, id, opts, olen);
				}
			} else if (code == CP_CONFACK && id == lcp_id) {
				fprintf(stderr,
					"gkiw-rhodium-ppp: RX LCP ConfAck id=%u\n",
					id);
				lcp_local_ack = true;
			} else if (code == CP_CONFREJ) {
				size_t pos = 0;
				while (pos + 2 <= olen) {
					uint8_t otype = opts[pos];
					uint8_t ol = opts[pos + 1];
					if (ol < 2 || pos + ol > olen)
						break;
					if (otype == LCP_OPT_ACCM) lcp_req_accm = false;
					if (otype == LCP_OPT_MAGIC) lcp_req_magic = false;
					if (otype == LCP_OPT_PFC) lcp_req_pfc = false;
					if (otype == LCP_OPT_ACFC) lcp_req_acfc = false;
					pos += ol;
				}
				next_tx = 0;
			} else if (code == CP_CONFNAK) {
				next_tx = 0;
			} else if (code == CP_ECHOREQ) {
				uint8_t rep[4];
				put_be32(rep, our_magic);
				ppp_send_cp(chan_fd, PPP_LCP, CP_ECHOREP, id,
					    rep, 4);
			} else if (code == CP_TERMREQ) {
				fprintf(stderr,
					"gkiw-rhodium-ppp: RX LCP TermReq, closing\n");
				ppp_send_cp(chan_fd, PPP_LCP, CP_TERMACK, id,
					    NULL, 0);
				break;
			}

			if (!lcp_opened && lcp_local_ack && lcp_peer_ack) {
				lcp_opened = true;
				uint32_t rx_accm = 0;
				int cflags = 0;

				ioctl(chan_fd, PPPIOCSASYNCMAP, &peer_accm);
				ioctl(chan_fd, PPPIOCSRASYNCMAP, &rx_accm);
				xaccm[0] = peer_accm;
				ioctl(chan_fd, PPPIOCSXASYNCMAP, xaccm);
				if (peer_pfc)
					cflags |= SC_COMP_PROT;
				if (peer_acfc)
					cflags |= SC_COMP_AC;
				ioctl(chan_fd, PPPIOCSFLAGS, &cflags);

				fprintf(stderr,
					"gkiw-rhodium-ppp: LCP OPENED (need_pap=%d)\n",
					need_pap);
				next_tx = 0;
			}
		} else if (proto == PPP_PAP) {
			if (code == PAP_AUTHACK) {
				fprintf(stderr, "gkiw-rhodium-ppp: PAP AUTH OK\n");
				pap_done = true;
				next_tx = 0;
			} else if (code == PAP_AUTHNAK) {
				fprintf(stderr, "gkiw-rhodium-ppp: PAP AUTH FAILED\n");
				break;
			}
		} else if (proto == PPP_IPCP) {
			if (code == CP_CONFREQ) {
				uint8_t rej[256];
				size_t rlen = 0, pos = 0;
				uint32_t req_peer_ip = 0;

				while (pos + 2 <= olen) {
					uint8_t otype = opts[pos];
					uint8_t ol = opts[pos + 1];
					if (ol < 2 || pos + ol > olen)
						break;
					if (otype == IPCP_OPT_ADDR && ol == 6) {
						memcpy(&req_peer_ip,
						       opts + pos + 2, 4);
					} else {
						if (rlen + ol <= sizeof(rej)) {
							memcpy(rej + rlen,
							       opts + pos, ol);
							rlen += ol;
						}
					}
					pos += ol;
				}
				if (rlen > 0) {
					fprintf(stderr,
						"gkiw-rhodium-ppp: TX IPCP ConfRej id=%u\n",
						id);
					ppp_send_cp(unit_fd, PPP_IPCP,
						    CP_CONFREJ, id, rej, rlen);
				} else {
					peer_ip = req_peer_ip;
					ipcp_peer_ack = true;
					fprintf(stderr,
						"gkiw-rhodium-ppp: TX IPCP ConfAck id=%u\n",
						id);
					ppp_send_cp(unit_fd, PPP_IPCP,
						    CP_CONFACK, id, opts, olen);
				}
			} else if (code == CP_CONFNAK) {
				size_t pos = 0;
				while (pos + 2 <= olen) {
					uint8_t otype = opts[pos];
					uint8_t ol = opts[pos + 1];
					if (ol < 2 || pos + ol > olen)
						break;
					if (otype == IPCP_OPT_ADDR && ol == 6)
						memcpy(&local_ip, opts + pos + 2, 4);
					else if (otype == IPCP_OPT_DNS1 && ol == 6)
						memcpy(&dns1, opts + pos + 2, 4);
					else if (otype == IPCP_OPT_DNS2 && ol == 6)
						memcpy(&dns2, opts + pos + 2, 4);
					pos += ol;
				}
				fprintf(stderr,
					"gkiw-rhodium-ppp: RX IPCP ConfNak -> retrying with carrier IP/DNS\n");
				next_tx = 0;
			} else if (code == CP_CONFREJ) {
				size_t pos = 0;
				while (pos + 2 <= olen) {
					uint8_t otype = opts[pos];
					uint8_t ol = opts[pos + 1];
					if (ol < 2 || pos + ol > olen)
						break;
					if (otype == IPCP_OPT_DNS1) ipcp_req_dns1 = false;
					if (otype == IPCP_OPT_DNS2) ipcp_req_dns2 = false;
					pos += ol;
				}
				next_tx = 0;
			} else if (code == CP_CONFACK && id == ipcp_id) {
				fprintf(stderr,
					"gkiw-rhodium-ppp: RX IPCP ConfAck id=%u\n",
					id);
				ipcp_local_ack = true;
			} else if (code == CP_TERMREQ) {
				ppp_send_cp(unit_fd, PPP_IPCP, CP_TERMACK, id,
					    NULL, 0);
				break;
			}

			if (!ipcp_opened && ipcp_local_ack && ipcp_peer_ack) {
				ipcp_opened = true;
				struct npioctl np = {
					.protocol = PPP_IP,
					.mode = NPMODE_PASS,
				};
				if (ioctl(unit_fd, PPPIOCSNPMODE, &np) < 0)
					perror("PPPIOCSNPMODE");
				configure_netif(ifname, local_ip, peer_ip, mtu,
						set_default_route, dns1, dns2);
			}
		} else {
			/* Unknown protocol (e.g. IPv6CP 0x8057 / CCP 0x80fd): send LCP Proto-Reject */
			uint8_t preq[128];
			size_t copy = flen < (ssize_t)sizeof(preq) ?
				      (size_t)flen : sizeof(preq);
			memcpy(preq, frame, copy);
			lcp_id++;
			ppp_send_cp(chan_fd, PPP_LCP, CP_PROTOREJ, lcp_id,
				    preq, copy);
		}
	}

	/* Clean teardown */
	lcp_id++;
	ppp_send_cp(chan_fd, PPP_LCP, CP_TERMREQ, lcp_id, NULL, 0);
	usleep(100000);
	ldisc = N_TTY;
	ioctl(tty_fd, TIOCSETD, &ldisc);
	close(unit_fd);
	close(chan_fd);
	if (tty_fd != ctrl_fd) {
		char resp[256];
		close(tty_fd);
		at_send(ctrl_fd, "AT+CGACT=0,1", resp, sizeof(resp), 2000);
	}
	close(ctrl_fd);
	return 0;
}
