/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal hardware volume-button daemon for HTC Touch Pro2 (Rhodium).
 * Listens to gpio-keys KEY_VOLUMEUP / KEY_VOLUMEDOWN and adjusts ALSA
 * "Playback Volume" (0..100) directly via /dev/snd/controlC0 ioctls.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sound/asound.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int open_gpio_keys(void)
{
	DIR *d = opendir("/dev/input");
	struct dirent *de;

	if (!d)
		return -1;
	while ((de = readdir(d)) != NULL) {
		char path[128], name[128];
		int fd;

		if (strncmp(de->d_name, "event", 5) != 0)
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		memset(name, 0, sizeof(name));
		if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
		    strstr(name, "gpio-keys")) {
			closedir(d);
			return fd;
		}
		close(fd);
	}
	closedir(d);
	return -1;
}

static void adjust_volume(int delta)
{
	struct snd_ctl_elem_value val;
	int fd, cur, next;

	fd = open("/dev/snd/controlC0", O_RDWR);
	if (fd < 0)
		return;

	memset(&val, 0, sizeof(val));
	val.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	snprintf((char *)val.id.name, sizeof(val.id.name), "Playback Volume");

	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &val) == 0) {
		cur = (int)val.value.integer.value[0];
		next = cur + delta;
		if (next < 0)
			next = 0;
		if (next > 100)
			next = 100;
		if (next != cur) {
			val.value.integer.value[0] = next;
			ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val);
		}
	}
	close(fd);
}

int main(void)
{
	struct input_event ev;
	int fd;

	for (;;) {
		fd = open_gpio_keys();
		if (fd >= 0)
			break;
		sleep(1);
	}

	while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
		if (ev.type == EV_KEY && (ev.value == 1 || ev.value == 2)) {
			if (ev.code == KEY_VOLUMEUP)
				adjust_volume(+5);
			else if (ev.code == KEY_VOLUMEDOWN)
				adjust_volume(-5);
		}
	}
	close(fd);
	return 0;
}
