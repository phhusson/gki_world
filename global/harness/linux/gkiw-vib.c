// SPDX-License-Identifier: GPL-2.0-only
/*
 * Find the PM8xxx vibrator force-feedback device and play a short rumble.
 *
 * The mainline pm8xxx-vibrator driver registers an input device named
 * "pm8xxx_vib_ffmemless" with EV_FF/FF_RUMBLE.  This tool locates its
 * /dev/input/eventN node through sysfs and plays one effect.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/ioctl.h>

#include <linux/input.h>

static int find_vib(char *path, size_t pathlen)
{
	DIR *dir;
	struct dirent *de;
	int found = 0;

	dir = opendir("/sys/class/input");
	if (!dir) {
		perror("opendir /sys/class/input");
		return -1;
	}

	while ((de = readdir(dir))) {
		char name_path[256], name[128];
		int fd;
		ssize_t n;

		if (strncmp(de->d_name, "event", 5))
			continue;

		snprintf(name_path, sizeof(name_path),
			 "/sys/class/input/%s/device/name", de->d_name);
		fd = open(name_path, O_RDONLY);
		if (fd < 0)
			continue;
		n = read(fd, name, sizeof(name) - 1);
		close(fd);
		if (n <= 0)
			continue;
		name[n] = '\0';
		name[strcspn(name, "\n")] = '\0';

		if (!strstr(name, "pm8xxx_vib") && !strstr(name, "vibrator") &&
		    !strstr(name, "haptic"))
			continue;

		printf("vibrator input: %s (%s)\n", name, de->d_name);
		snprintf(path, pathlen, "/dev/input/%s", de->d_name);
		found = 1;
		break;
	}
	closedir(dir);

	if (!found)
		fprintf(stderr, "no vibrator input device found\n");
	return found ? 0 : -1;
}

int main(int argc, char **argv)
{
	struct ff_effect effect;
	struct input_event ev;
	char path[128];
	int fd, seconds = 2;

	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);

	if (argc > 1)
		seconds = atoi(argv[1]);
	if (seconds <= 0)
		seconds = 1;

	if (find_vib(path, sizeof(path)))
		return 1;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		perror(path);
		return 1;
	}

	memset(&effect, 0, sizeof(effect));
	effect.type = FF_RUMBLE;
	effect.id = -1;
	effect.direction = 0;
	effect.u.rumble.strong_magnitude = 0xffff;
	effect.u.rumble.weak_magnitude = 0x8000;
	effect.replay.length = seconds * 1000;

	if (ioctl(fd, EVIOCSFF, &effect)) {
		perror("EVIOCSFF");
		close(fd);
		return 1;
	}

	memset(&ev, 0, sizeof(ev));
	ev.type = EV_FF;
	ev.code = effect.id;
	ev.value = 1;
	if (write(fd, &ev, sizeof(ev)) != sizeof(ev)) {
		perror("write EV_FF");
		close(fd);
		return 1;
	}

	printf("vibrating for %d s\n", seconds);
	sleep(seconds);

	ev.value = 0;
	write(fd, &ev, sizeof(ev));
	ioctl(fd, EVIOCRMFF, effect.id);
	close(fd);
	return 0;
}
