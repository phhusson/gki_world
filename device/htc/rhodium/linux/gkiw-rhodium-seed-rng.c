// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal one-shot CRNG seeder for MSM7200A (ARM1136, no HWRNG).
 * Collects boot-time clock/interrupt/ADC jitter and feeds RNDADDENTROPY so
 * getrandom() callers (e.g. wpa_supplicant/OpenSSL) do not block at boot.
 */
#include <fcntl.h>
#include <linux/random.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static void mix_file(const char *path, uint32_t *pool, size_t nwords)
{
	unsigned char buf[512];
	int fd = open(path, O_RDONLY);
	ssize_t n;
	size_t i;

	if (fd < 0)
		return;
	n = read(fd, buf, sizeof(buf));
	close(fd);
	for (i = 0; i < (size_t)(n > 0 ? n : 0); i++) {
		size_t w = i % nwords;
		pool[w] = (pool[w] << 5) ^ (pool[w] >> 27) ^ buf[i] ^ (uint32_t)(i * 0x9e3779b9u);
	}
}

int main(void)
{
	struct {
		int entropy_count;
		int buf_size;
		uint32_t buf[16];
	} req;
	struct timespec ts;
	int fd, i;

	memset(&req, 0, sizeof(req));
	for (i = 0; i < 16; i++) {
		clock_gettime(CLOCK_MONOTONIC, &ts);
		req.buf[i] ^= (uint32_t)ts.tv_nsec ^ ((uint32_t)ts.tv_sec << 13);
		clock_gettime(CLOCK_REALTIME, &ts);
		req.buf[i] ^= (uint32_t)ts.tv_nsec ^ ((uint32_t)ts.tv_sec << 7);
		usleep(200);
	}
	mix_file("/proc/interrupts", req.buf, 16);
	mix_file("/proc/stat", req.buf, 16);
	mix_file("/sys/class/power_supply/battery/voltage_now", req.buf, 16);

	req.buf_size = sizeof(req.buf);
	req.entropy_count = req.buf_size * 8;

	fd = open("/dev/urandom", O_WRONLY);
	if (fd < 0)
		return 1;
	if (ioctl(fd, RNDADDENTROPY, &req) < 0) {
		close(fd);
		return 1;
	}
	close(fd);
	return 0;
}
