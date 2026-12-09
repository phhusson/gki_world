// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny GPIO line reader for the gki_world bringup initramfs.
 *
 *   gkiw-gpio <chip> <offset> [offset...] [-u]
 *
 * Requests the lines as inputs through the GPIO v2 character device and
 * prints their levels.  It does not change the pinmux, so it can sample a pad
 * that a peripheral currently owns (the input data register usually still
 * reflects the pad).  -u asks for an internal pull-up.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/gpio.h>

int main(int argc, char **argv)
{
	char path[32];
	struct gpio_v2_line_request req;
	struct gpio_v2_line_values val;
	int chip, n, fd, i, pull = 0;

	if (argc < 3) {
		fprintf(stderr, "usage: %s <chip> <offset>... [-u]\n", argv[0]);
		return 1;
	}

	chip = atoi(argv[1]);
	n = argc - 2;
	if (n >= 1 && !strcmp(argv[argc - 1], "-u")) {
		pull = 1;
		n--;
	}
	if (n < 1 || n > 64) {
		fprintf(stderr, "invalid line count %d\n", n);
		return 1;
	}

	snprintf(path, sizeof(path), "/dev/gpiochip%d", chip);
	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return 1;
	}

	memset(&req, 0, sizeof(req));
	req.num_lines = n;
	for (i = 0; i < n; i++)
		req.offsets[i] = strtoul(argv[2 + i], NULL, 0);
	strncpy(req.consumer, "gkiw-gpio", sizeof(req.consumer) - 1);
	req.config.flags = GPIO_V2_LINE_FLAG_INPUT;
	if (pull)
		req.config.flags |= GPIO_V2_LINE_FLAG_BIAS_PULL_UP;

	if (ioctl(fd, GPIO_V2_GET_LINE_IOCTL, &req) < 0) {
		fprintf(stderr, "get-line %s: %s\n", path, strerror(errno));
		return 1;
	}

	memset(&val, 0, sizeof(val));
	val.mask = (n == 64) ? ~0ULL : ((1ULL << n) - 1);
	if (ioctl(req.fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &val) < 0) {
		fprintf(stderr, "get-values: %s\n", strerror(errno));
		return 1;
	}

	for (i = 0; i < n; i++)
		printf("line %s = %d\n", argv[2 + i],
		       (int)((val.bits >> i) & 1));

	return 0;
}
