// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny Bluetooth bring-up check for the gki_world initramfs.
 *
 * Opens hci0 through the raw HCI socket, brings it up (which runs the
 * driver's setup/HCI reset), reads the local version and BD address, then
 * optionally performs an LE scan and prints advertising reports.
 *
 * Usage: gkiw-bt [info|scan [seconds]]
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif

#define BTPROTO_HCI	1
#define HCI_CHANNEL_RAW	0
#define HCI_CHANNEL_USER	1
#define HCI_CHANNEL_CONTROL	3
#define HCI_DEV_NONE		0xffff
#define MGMT_OP_SET_PUBLIC_ADDRESS	0x0039

static int use_user_channel;
static int use_down;

#define SOL_HCI		0
#define HCI_FILTER	2

struct sockaddr_hci {
	sa_family_t hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

/* Must match include/net/bluetooth/hci_sock.h (32-bit: unsigned long = 4). */
struct hci_filter {
	uint32_t type_mask;
	uint32_t event_mask[2];
	unsigned short opcode;
};

#define HCIDEVUP	_IOW('H', 201, int)
#define HCIDEVDOWN	_IOW('H', 202, int)

#define HCI_COMMAND_PKT	0x01
#define HCI_EVENT_PKT	0x04

#define HCI_EV_CMD_COMPLETE	0x0e
#define HCI_EV_CMD_STATUS	0x0f
#define HCI_EV_LE_META		0x3e
#define HCI_EV_LE_ADV_REPORT	0x02

#define HCI_OP_READ_LOCAL_VERSION	0x1001
#define HCI_OP_READ_BD_ADDR		0x1009
#define HCI_OP_LE_SET_SCAN_PARAM	0x200b
#define HCI_OP_LE_SET_SCAN_ENABLE	0x200c

static int hci_open(int dev)
{
	struct sockaddr_hci sa;
	int fd;

	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0) {
		perror("socket");
		return -1;
	}

	memset(&sa, 0, sizeof(sa));
	sa.hci_family = AF_BLUETOOTH;
	sa.hci_dev = dev;
	sa.hci_channel = use_user_channel ? HCI_CHANNEL_USER : HCI_CHANNEL_RAW;

	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("bind");
		close(fd);
		return -1;
	}

	/*
	 * The default raw-socket filter accepts nothing, so install one that
	 * passes every HCI event.  Without this the command responses are
	 * silently dropped and every command times out.  The user channel
	 * delivers every event by itself and rejects the filter.
	 */
	if (!use_user_channel) {
		struct hci_filter flt = {
			.type_mask = 1UL << HCI_EVENT_PKT,
			.event_mask = { ~0U, ~0U },
			.opcode = 0,
		};

		if (setsockopt(fd, SOL_HCI, HCI_FILTER, &flt,
			       sizeof(flt)) < 0)
			perror("HCI_FILTER");
	}

	if (use_down) {
		if (ioctl(fd, HCIDEVDOWN, dev) < 0 && errno != EALREADY) {
			perror("HCIDEVDOWN");
			close(fd);
			return -1;
		}
		return fd;
	}

	if (!use_user_channel &&
	    ioctl(fd, HCIDEVUP, dev) < 0 && errno != EALREADY) {
		perror("HCIDEVUP");
		close(fd);
		return -1;
	}

	return fd;
}

static int hci_read_event(int fd, unsigned char *buf, size_t len, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int n;

	if (poll(&pfd, 1, timeout_ms) <= 0)
		return -1;
	n = read(fd, buf, len);
	return n < 0 ? -1 : n;
}

/*
 * Send an HCI command and wait for its Command Complete, copying the
 * command-specific return parameters (without the leading status byte).
 */
static int hci_cmd(int fd, uint16_t op, const unsigned char *param,
		   unsigned char plen, unsigned char *ret, int ret_max)
{
	unsigned char cmd[64];
	unsigned char ev[256];
	const char *dbg = getenv("GKIW_BT_DEBUG");
	int i, n, k;

	if (plen + 4 > sizeof(cmd))
		return -1;
	cmd[0] = HCI_COMMAND_PKT;
	cmd[1] = op & 0xff;
	cmd[2] = op >> 8;
	cmd[3] = plen;
	memcpy(cmd + 4, param, plen);

	if (write(fd, cmd, plen + 4) != plen + 4) {
		perror("write HCI cmd");
		return -1;
	}

	for (i = 0; i < 40; i++) {
		n = hci_read_event(fd, ev, sizeof(ev), 1000);
		if (n < 0)
			return -1;
		if (dbg) {
			fprintf(stderr, "ev[%d]:", n);
			for (k = 0; k < n; k++)
				fprintf(stderr, " %02x", ev[k]);
			fprintf(stderr, "\n");
		}
		if (n < 7 || ev[0] != HCI_EVENT_PKT)
			continue;
		if (ev[1] != HCI_EV_CMD_COMPLETE)
			continue;
		/* ev[3] = num_cmds, ev[4..5] = opcode, ev[6] = status. */
		if (ev[4] != (op & 0xff) || ev[5] != (op >> 8))
			continue;

		if (ret && ret_max > 0) {
			int rlen = n - 7;
			if (rlen > ret_max)
				rlen = ret_max;
			if (rlen > 0)
				memcpy(ret, ev + 7, rlen);
		}
		return ev[6];
	}

	return -1;
}

static void print_bdaddr(const unsigned char *a)
{
	/* HCI reports little-endian: a[0] is the LAP low byte. */
	printf("%02x:%02x:%02x:%02x:%02x:%02x",
	       a[5], a[4], a[3], a[2], a[1], a[0]);
}

static int show_info(int fd)
{
	unsigned char r[16];
	int rc;

	rc = hci_cmd(fd, HCI_OP_READ_LOCAL_VERSION, NULL, 0, r, sizeof(r));
	if (rc < 0) {
		printf("READ_LOCAL_VERSION: no response (rc=%d)\n", rc);
		return -1;
	}
	printf("status=%d hci_version=0x%02x hci_rev=0x%04x "
	       "lmp_version=0x%02x manufacturer=0x%04x lmp_subver=0x%04x\n",
	       rc, r[0], r[1] | (r[2] << 8), r[3], r[4] | (r[5] << 8),
	       r[6] | (r[7] << 8));

	rc = hci_cmd(fd, HCI_OP_READ_BD_ADDR, NULL, 0, r, sizeof(r));
	if (rc < 0) {
		printf("READ_BD_ADDR: no response (rc=%d)\n", rc);
		return -1;
	}
	printf("bd_addr=");
	print_bdaddr(r);
	printf(" (status=%d)\n", rc);

	return 0;
}

static int le_scan(int fd, int seconds)
{
	unsigned char p[16], ev[256];
	time_t end = time(NULL) + seconds;
	const char *dbg = getenv("GKIW_BT_DEBUG");
	int rc, n, k, reports = 0;

	/* Ensure LE Advertising Report Event (bit 1) is unmasked (BT 4.0 mask). */
	memset(p, 0, 8);
	p[0] = 0x1f;
	rc = hci_cmd(fd, 0x2001, p, 8, NULL, 0);
	if (dbg)
		fprintf(stderr, "LE_SET_EVENT_MASK: status=%d\n", rc);

	p[0] = 0x01;		/* active scan */
	p[1] = 0x60; p[2] = 0x00;	/* interval 60 ms */
	p[3] = 0x30; p[4] = 0x00;	/* window 30 ms */
	p[5] = 0x00;		/* public address */
	p[6] = 0x00;		/* accept all */
	rc = hci_cmd(fd, HCI_OP_LE_SET_SCAN_PARAM, p, 7, NULL, 0);
	printf("LE_SET_SCAN_PARAM: status=%d\n", rc);
	if (rc)
		return -1;

	p[0] = 0x01; p[1] = 0x00;	/* enable, no duplicate filter */
	rc = hci_cmd(fd, HCI_OP_LE_SET_SCAN_ENABLE, p, 2, NULL, 0);
	printf("LE_SET_SCAN_ENABLE: status=%d\n", rc);
	if (rc)
		return -1;

	while (time(NULL) < end) {
		n = hci_read_event(fd, ev, sizeof(ev), 1000);
		if (n < 0)
			continue;
		if (dbg) {
			fprintf(stderr, "scan ev[%d]:", n);
			for (k = 0; k < n; k++)
				fprintf(stderr, " %02x", ev[k]);
			fprintf(stderr, "\n");
		}
		if (n < 5 || ev[0] != HCI_EVENT_PKT ||
		    ev[1] != HCI_EV_LE_META || ev[3] != HCI_EV_LE_ADV_REPORT)
			continue;

		/* ev[4] = num_reports, ev[5] = event_type, ev[6] = addr_type,
		 * ev[7..12] = addr, ev[13] = data_len, then data, then RSSI.
		 */
		if (ev[4] < 1 || n < 15)
			continue;
		reports++;
		printf("adv type=0x%02x addr_type=%u addr=",
		       ev[5], ev[6]);
		print_bdaddr(ev + 7);
		printf(" rssi=%d", (int)(signed char)ev[14 + ev[13]]);
		if (ev[13] > 0) {
			int i;
			printf(" data=");
			for (i = 0; i < ev[13]; i++)
				printf("%02x", ev[14 + i]);
		}
		printf("\n");
	}
	printf("LE_SCAN total_reports=%d\n", reports);

	p[0] = 0x00; p[1] = 0x00;
	hci_cmd(fd, HCI_OP_LE_SET_SCAN_ENABLE, p, 2, NULL, 0);

	return 0;
}

static int set_public_addr(int dev, const char *addr)
{
	unsigned int b[6];
	uint8_t msg[12], ev[64];
	struct sockaddr_hci sa;
	struct pollfd pfd;
	int fd, i;

	if (sscanf(addr, "%x:%x:%x:%x:%x:%x",
		   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
		fprintf(stderr, "invalid bdaddr: %s\n", addr);
		return -1;
	}

	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0) {
		perror("socket");
		return -1;
	}

	memset(&sa, 0, sizeof(sa));
	sa.hci_family = AF_BLUETOOTH;
	sa.hci_dev = HCI_DEV_NONE;
	sa.hci_channel = HCI_CHANNEL_CONTROL;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("bind");
		close(fd);
		return -1;
	}

	msg[0] = MGMT_OP_SET_PUBLIC_ADDRESS & 0xff;
	msg[1] = MGMT_OP_SET_PUBLIC_ADDRESS >> 8;
	msg[2] = dev & 0xff;
	msg[3] = (dev >> 8) & 0xff;
	msg[4] = 6;
	msg[5] = 0;
	for (i = 0; i < 6; i++)
		msg[6 + i] = (uint8_t)b[5 - i];

	if (write(fd, msg, sizeof(msg)) != (ssize_t)sizeof(msg)) {
		perror("write");
		close(fd);
		return -1;
	}

	pfd.fd = fd;
	pfd.events = POLLIN;
	for (i = 0; i < 8; i++) {
		ssize_t n;
		uint16_t evop, cop;

		if (poll(&pfd, 1, 2000) <= 0)
			break;
		n = read(fd, ev, sizeof(ev));
		if (n < 9)
			continue;
		evop = (uint16_t)ev[0] | ((uint16_t)ev[1] << 8);
		cop = (uint16_t)ev[6] | ((uint16_t)ev[7] << 8);
		if ((evop == 0x0001 || evop == 0x0002) &&
		    cop == MGMT_OP_SET_PUBLIC_ADDRESS) {
			uint8_t status = ev[8];
			close(fd);
			if (status) {
				fprintf(stderr, "SET_PUBLIC_ADDRESS failed: status=%u\n", status);
				return -1;
			}
			printf("set hci%d bd_addr to %s\n", dev, addr);
			return 0;
		}
	}

	fprintf(stderr, "SET_PUBLIC_ADDRESS timed out\n");
	close(fd);
	return -1;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "info";
	int seconds = argc > 2 ? atoi(argv[2]) : 8;
	int fd;

	if (!strcmp(mode, "set-addr")) {
		if (argc < 3) {
			fprintf(stderr, "usage: %s set-addr <XX:XX:XX:XX:XX:XX> [dev]\n", argv[0]);
			return 1;
		}
		return set_public_addr(argc > 3 ? atoi(argv[3]) : 0, argv[2]) ? 1 : 0;
	}

	if (!strcmp(mode, "user"))
		use_user_channel = 1;
	if (!strcmp(mode, "uscan")) {
		use_user_channel = 1;
		mode = "scan";
	}
	if (!strcmp(mode, "down"))
		use_down = 1;

	fd = hci_open(0);
	if (fd < 0)
		return 1;

	if (use_down) {
		close(fd);
		return 0;
	}

	if (!strcmp(mode, "info") || !strcmp(mode, "user"))
		return show_info(fd) ? 1 : 0;

	if (!strcmp(mode, "scan")) {
		if (show_info(fd))
			return 1;
		return le_scan(fd, seconds) ? 1 : 0;
	}

	fprintf(stderr, "usage: %s [info|scan [seconds]|set-addr <mac> [dev]]\n", argv[0]);
	return 1;
}
