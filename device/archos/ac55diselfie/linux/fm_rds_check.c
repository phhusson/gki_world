#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void send_ack(int fd, uint16_t op, const uint8_t *p, uint8_t plen)
{
	uint8_t pkt[260], rx[512];
	pkt[0] = op & 0xff;
	pkt[1] = (op >> 8) & 0xff;
	pkt[2] = plen;
	if (plen && p)
		memcpy(pkt + 3, p, plen);
	if (write(fd, pkt, 3 + plen) < 0)
		return;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	for (int i = 0; i < 6; i++) {
		if (poll(&pfd, 1, 500) <= 0)
			break;
		ssize_t r = read(fd, rx, sizeof(rx));
		if (r <= 0)
			break;
		if ((rx[0] == 0x0f || rx[0] == 0x10) && r >= 6) {
			uint16_t rop = (uint16_t)rx[3] | ((uint16_t)rx[4] << 8);
			if (rop == op)
				break;
		}
	}
}

static void scan_rds(int fd, uint32_t khz, int secs)
{
	uint8_t pkt[7] = {
		0x01, 0x54, 0x04,
		khz & 0xff, (khz >> 8) & 0xff, (khz >> 16) & 0xff, (khz >> 24) & 0xff,
	};
	write(fd, pkt, sizeof(pkt));

	char ps[9] = "";
	char rt[65] = "";
	uint16_t pi = 0;
	int rds_lock = 0, stereo = 0;
	int8_t rssi = -128;
	uint8_t sinr = 0;

	uint8_t rx[512];
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	for (int t = 0; t < secs * 5; t++) {
		if (poll(&pfd, 1, 200) <= 0)
			continue;
		ssize_t r = read(fd, rx, sizeof(rx));
		if (r <= 0)
			break;
		if (rx[0] == 0x01 && r >= 14) {
			rssi = (int8_t)rx[8];
			stereo = rx[9];
			rds_lock |= rx[10];
			sinr = rx[13];
		} else if (rx[0] == 0x02 && r >= 3) {
			stereo = rx[2];
		} else if (rx[0] == 0x03 && r >= 3) {
			rds_lock = rx[2];
		} else if (rx[0] == 0x09 && r >= 19) {
			/* EV 0x09 (PS): PI at [2..3] LE, count at [9], 9-byte NUL-term entries at [10..] */
			pi = (uint16_t)rx[2] | ((uint16_t)rx[3] << 8);
			uint8_t cnt = rx[9];
			for (uint8_t k = 0; k < cnt && 10 + (k + 1) * 9 <= r; k++) {
				const char *s = (const char *)(rx + 10 + k * 9);
				if (s[0] != '\0')
					snprintf(ps, sizeof(ps), "%.8s", s);
			}
		} else if (rx[0] == 0x0a && r >= 8) {
			/* EV 0x0a (RT): PI at [2..3] LE, NUL-term string at [7..] */
			if (!pi)
				pi = (uint16_t)rx[2] | ((uint16_t)rx[3] << 8);
			int maxlen = (int)(r - 7);
			if (maxlen > 64)
				maxlen = 64;
			snprintf(rt, sizeof(rt), "%.*s", maxlen, (const char *)(rx + 7));
			for (int k = (int)strlen(rt) - 1; k >= 0 && rt[k] == ' '; k--)
				rt[k] = '\0';
		}
		if (ps[0] && rt[0])
			break;
	}
	printf("%5.1f MHz | rssi=%4d dBm | sinr=%3u | st=%d | rds=%d | PI=0x%04x | PS='%s'%s%s%s\n",
	       khz / 1000.0, rssi, sinr, stereo, rds_lock, pi, ps,
	       rt[0] ? " | RT='" : "", rt[0] ? rt : "", rt[0] ? "'" : "");
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/rpmsg0";
	int secs = 10;
	if (argc >= 2)
		secs = atoi(argv[1]);

	int fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror(dev);
		return 1;
	}

	send_ack(fd, 0x4c02, NULL, 0);
	usleep(200000);
	send_ack(fd, 0x4c01, NULL, 0);
	uint8_t evmask[4] = { 0xff, 0xff, 0x00, 0x00 };
	send_ack(fd, 0x4c16, evmask, 4);
	uint8_t rds_on = 1;
	send_ack(fd, 0x4c10, &rds_on, 1);
	uint8_t rds_grp[5] = { 0x0f, 0x00, 0x00, 0x00, 0x01 };
	send_ack(fd, 0x4c12, rds_grp, 5);
	uint8_t rds_grp_proc = 0x03;
	send_ack(fd, 0x4c13, &rds_grp_proc, 1);

	if (argc >= 3) {
		for (int i = 2; i < argc; i++)
			scan_rds(fd, (uint32_t)strtoul(argv[i], NULL, 0), secs);
	} else {
		uint32_t freqs[] = { 96000, 91700, 105900, 103500, 101900 };
		for (size_t i = 0; i < sizeof(freqs) / sizeof(freqs[0]); i++)
			scan_rds(fd, freqs[i], secs);
	}

	send_ack(fd, 0x4c02, NULL, 0);
	close(fd);
	return 0;
}
