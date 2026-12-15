// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny SNTP client for the gkiw initramfs.
 *
 * The initramfs has no RTC-backed wall clock, so before GNSS assistance
 * (XTRA predicted orbits / time injection) can be useful we need UTC.
 * This sends a single SNTP request to a few public servers and steps
 * CLOCK_REALTIME to the server transmit time plus half the measured
 * round-trip time.  No authentication/discipline loop; the board boot
 * script retries it until the network is up and resyncs periodically.
 *
 * Usage: gkiw-ntp [-n] [-t seconds] [server ...]
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define NTP_EPOCH_DELTA 2208988800ULL
#define NTP_PORT "123"

static const char *default_servers[] = {
	"time.cloudflare.com",
	"time.google.com",
	"pool.ntp.org",
};

static uint32_t get_be32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int sntp_query(const char *server, int timeout_sec,
		      struct timespec *result)
{
	struct addrinfo hints, *res = NULL, *ai;
	struct pollfd pfd;
	unsigned char req[48], reply[256];
	struct timespec mono_send, mono_recv, now;
	struct timeval tv_before, tv_after;
	uint32_t secs, frac, rtt_ms = 0;
	uint64_t ns;
	int fd = -1, rc, ret = -1;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	hints.ai_protocol = IPPROTO_UDP;
	rc = getaddrinfo(server, NTP_PORT, &hints, &res);
	if (rc || !res) {
		fprintf(stderr, "ntp: resolve %s: %s\n", server,
			gai_strerror(rc));
		return -1;
	}

	for (ai = res; ai; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC,
			    ai->ai_protocol);
		if (fd < 0)
			continue;
		if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
			break;
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	if (fd < 0) {
		fprintf(stderr, "ntp: connect %s: %s\n", server,
			strerror(errno));
		return -1;
	}

	memset(req, 0, sizeof(req));
	req[0] = 0x23;	/* LI=0, VN=4, Mode=3 (client) */
	clock_gettime(CLOCK_MONOTONIC, &mono_send);
	gettimeofday(&tv_before, NULL);
	if (send(fd, req, sizeof(req), 0) != (ssize_t)sizeof(req)) {
		fprintf(stderr, "ntp: send %s: %s\n", server, strerror(errno));
		goto out;
	}

	pfd.fd = fd;
	pfd.events = POLLIN;
	rc = poll(&pfd, 1, timeout_sec * 1000);
	if (rc <= 0) {
		fprintf(stderr, "ntp: %s: %s\n", server,
			rc == 0 ? "timeout" : strerror(errno));
		goto out;
	}
	rc = recv(fd, reply, sizeof(reply), 0);
	clock_gettime(CLOCK_MONOTONIC, &mono_recv);
	gettimeofday(&tv_after, NULL);
	if (rc < 48) {
		fprintf(stderr, "ntp: %s: short reply (%d)\n", server, rc);
		goto out;
	}
	if ((reply[0] & 0x07) != 4 || reply[1] == 0 ||
	    (reply[0] & 0xc0) == 0xc0) {
		fprintf(stderr, "ntp: %s: bad reply (mode=%u stratum=%u)\n",
			server, reply[0] & 0x07, reply[1]);
		goto out;
	}
	secs = get_be32(reply + 40);
	frac = get_be32(reply + 44);
	if ((uint64_t)secs <= NTP_EPOCH_DELTA) {
		fprintf(stderr, "ntp: %s: invalid transmit timestamp\n",
			server);
		goto out;
	}

	ns = ((uint64_t)frac * 1000000000ULL) >> 32;
	ns += (uint64_t)((tv_after.tv_sec - tv_before.tv_sec) * 1000000000LL +
			 (tv_after.tv_usec - tv_before.tv_usec) * 1000LL) / 2;
	if (mono_recv.tv_sec > mono_send.tv_sec ||
	    (mono_recv.tv_sec == mono_send.tv_sec &&
	     mono_recv.tv_nsec >= mono_send.tv_nsec)) {
		uint64_t rtt_ns =
			(uint64_t)(mono_recv.tv_sec - mono_send.tv_sec) *
				1000000000ULL +
			(uint64_t)(mono_recv.tv_nsec - mono_send.tv_nsec);

		rtt_ms = (uint32_t)(rtt_ns / 1000000ULL);
	}

	result->tv_sec = (time_t)((uint64_t)secs - NTP_EPOCH_DELTA);
	result->tv_nsec = 0;
	result->tv_sec += (time_t)(ns / 1000000000ULL);
	result->tv_nsec = (long)(ns % 1000000000ULL);
	clock_gettime(CLOCK_MONOTONIC, &now);
	(void)now;
	printf("ntp: %s rtt=%ums -> %lld.%09ld\n", server, rtt_ms,
	       (long long)result->tv_sec, result->tv_nsec);
	ret = 0;
out:
	close(fd);
	return ret;
}

int main(int argc, char **argv)
{
	const char **servers = default_servers;
	int nservers = (int)(sizeof(default_servers) /
			     sizeof(default_servers[0]));
	int timeout = 3, dry_run = 0, i, opt;

	while ((opt = getopt(argc, argv, "nt:h")) != -1) {
		switch (opt) {
		case 'n':
			dry_run = 1;
			break;
		case 't':
			timeout = atoi(optarg);
			if (timeout < 1)
				timeout = 1;
			break;
		case 'h':
		default:
			fprintf(stderr,
				"usage: %s [-n] [-t seconds] [server ...]\n",
				argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}
	if (optind < argc) {
		servers = (const char **)&argv[optind];
		nservers = argc - optind;
	}

	for (i = 0; i < nservers; i++) {
		struct timespec ts;
		char stamp[64];
		struct tm tm;

		if (sntp_query(servers[i], timeout, &ts))
			continue;
		if (dry_run) {
			printf("ntp: dry run, not setting clock\n");
			return 0;
		}
		if (clock_settime(CLOCK_REALTIME, &ts)) {
			fprintf(stderr, "ntp: clock_settime: %s\n",
				strerror(errno));
			return 1;
		}
		gmtime_r(&ts.tv_sec, &tm);
		strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm);
		printf("ntp: system clock set to %s\n", stamp);
		return 0;
	}
	fprintf(stderr, "ntp: no server reachable\n");
	return 1;
}
