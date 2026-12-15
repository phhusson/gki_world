// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read the switch state of an input jack device (e.g. a headset jack)
 * from the gki_world initramfs.
 *
 *   gkiw-jack [-q] [name-substring]
 *
 * Scans /dev/input/event* for an input device whose name contains the
 * substring (default "Jack"), queries EVIOCGSW, and exits 0 when a
 * headphone or microphone is inserted, 1 when nothing is plugged in, and
 * 2 on error.  With -q nothing is printed.
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/ioctl.h>

/* Avoid <fcntl.h>/<unistd.h> pulling in host kernel headers with the
 * cross toolchain used for the initramfs. */
extern int open(const char *path, int flags, ...);
extern int close(int fd);
#define O_RDONLY	0
#define O_NONBLOCK	04000

/* Values from <linux/input.h>; kept local so the helper builds without
 * the kernel headers installed in the cross sysroot. */
#define EVIOCGNAME(len)	_IOC(_IOC_READ, 'E', 0x06, len)
#define EVIOCGSW(len)	_IOC(_IOC_READ, 'E', 0x1b, len)
#define SW_HEADPHONE_INSERT	0x02
#define SW_MICROPHONE_INSERT	0x04

#define MAX_EVENTS 64

int main(int argc, char **argv)
{
	const char *needle = "Jack";
	int quiet = 0;
	int a, fd = -1;
	unsigned long sw = 0;
	char name[256];

	for (a = 1; a < argc; a++) {
		if (!strcmp(argv[a], "-q")) {
			quiet = 1;
		} else {
			needle = argv[a];
		}
	}

	for (a = 0; a < MAX_EVENTS; a++) {
		char path[64];

		snprintf(path, sizeof(path), "/dev/input/event%d", a);
		fd = open(path, O_RDONLY | O_NONBLOCK);
		if (fd < 0)
			continue;

		memset(name, 0, sizeof(name));
		if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
			close(fd);
			fd = -1;
			continue;
		}
		if (!strstr(name, needle)) {
			close(fd);
			fd = -1;
			continue;
		}

		if (ioctl(fd, EVIOCGSW(sizeof(sw)), &sw) < 0) {
			fprintf(stderr, "EVIOCGSW failed\n");
			close(fd);
			return 2;
		}
		close(fd);

		if (!quiet) {
			printf("%s: headphone=%d microphone=%d\n", name,
			       !!(sw & (1UL << SW_HEADPHONE_INSERT)),
			       !!(sw & (1UL << SW_MICROPHONE_INSERT)));
		}
		return (sw & ((1UL << SW_HEADPHONE_INSERT) |
			      (1UL << SW_MICROPHONE_INSERT))) ? 0 : 1;
	}

	if (!quiet)
		fprintf(stderr, "no input device matching '%s'\n", needle);
	return 2;
}
