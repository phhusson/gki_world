/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Low-latency hardware Power-button daemon for HTC Touch Pro2 (Rhodium).
 *
 * Replaces the ~1.1 s systemd-logind -> systemd-suspend.service -> systemd-sleep
 * chain with direct kernel suspend:
 *   - Short press (< 3 s): immediately blanks the LCD backlight (bl_power=4,
 *     < 5 ms) and writes "mem" directly to /sys/power/state, then restores
 *     bl_power=0 immediately on resume with a 1.2 s wake cooldown.
 *   - Long press (>= 3 s): invokes `systemctl poweroff`.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define BL_POWER_PATH		"/sys/class/backlight/rhodium-backlight/bl_power"
#define POWER_STATE_PATH	"/sys/power/state"
#define LONG_PRESS_MS		3000
#define WAKE_COOLDOWN_MS	1200

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int write_sysfs(const char *path, const char *val)
{
	int fd, ret = -1;
	size_t len = strlen(val);

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (write(fd, val, len) == (ssize_t)len)
		ret = 0;
	close(fd);
	return ret;
}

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
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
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

static void drain_events(int fd)
{
	struct input_event ev;

	while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
		;
}

static void do_suspend(int ev_fd)
{
	write_sysfs(BL_POWER_PATH, "4\n");
	write_sysfs(POWER_STATE_PATH, "mem\n");
	write_sysfs(BL_POWER_PATH, "0\n");
	drain_events(ev_fd);
}

static void do_poweroff(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		execl("/bin/systemctl", "systemctl", "poweroff", (char *)NULL);
		execl("/usr/bin/systemctl", "systemctl", "poweroff", (char *)NULL);
		_exit(127);
	}
}

int main(void)
{
	struct pollfd pfd;
	struct input_event ev;
	int fd;
	int holding = 0;
	int ignore_release = 0;
	int64_t press_ms = 0;
	int64_t ignore_until_ms = 0;

	signal(SIGCHLD, SIG_IGN);

	for (;;) {
		fd = open_gpio_keys();
		if (fd >= 0)
			break;
		sleep(1);
	}

	pfd.fd = fd;
	pfd.events = POLLIN;

	for (;;) {
		int timeout = -1;
		int r;

		if (holding) {
			int64_t elapsed = now_ms() - press_ms;

			if (elapsed >= LONG_PRESS_MS) {
				holding = 0;
				do_poweroff();
				ignore_until_ms = now_ms() + 5000;
				continue;
			}
			timeout = (int)(LONG_PRESS_MS - elapsed);
		}

		r = poll(&pfd, 1, timeout);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0) {
			if (holding) {
				holding = 0;
				do_poweroff();
				ignore_until_ms = now_ms() + 5000;
			}
			continue;
		}

		while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
			if (ev.type != EV_KEY || ev.code != KEY_POWER)
				continue;
			if (ev.value == 1) {
				int64_t t = now_ms();

				if (t < ignore_until_ms) {
					ignore_release = 1;
				} else {
					ignore_release = 0;
					holding = 1;
					press_ms = t;
				}
			} else if (ev.value == 0) {
				if (ignore_release) {
					ignore_release = 0;
				} else if (holding) {
					holding = 0;
					do_suspend(fd);
					ignore_until_ms = now_ms() + WAKE_COOLDOWN_MS;
					break;
				}
			}
		}
	}

	close(fd);
	return 0;
}
