// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal mainline bringup init.
 *
 * Proves userspace was reached, reports the USB UDC state, and runs a tiny
 * command console on the gadget serial port (/dev/ttyGS0).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int kmsg = -1;
static int tty = -1;

static void klog(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0 && kmsg >= 0)
		write(kmsg, buf, n);
}

static void tty_puts(const char *s)
{
	if (tty >= 0)
		write(tty, s, strlen(s));
}

static void tty_printf(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0 && tty >= 0)
		write(tty, buf, n);
}

static void cat_to_tty(const char *path)
{
	char buf[768];
	int fd, n;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		tty_printf("%s: empty\r\n", path);
		return;
	}
	buf[n] = '\0';
	tty_printf("%s: %s\r\n", path, buf);
}

static void list_to_tty(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *de;

	if (!d) {
		tty_printf("opendir %s: %d\r\n", path, errno);
		return;
	}
	tty_printf("%s:\r\n", path);
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		tty_printf("  %s\r\n", de->d_name);
	}
	closedir(d);
}

static void report(void)
{
	DIR *d;
	struct dirent *de;

	klog("gkiw: mainline initramfs alive\n");
	tty_puts("\r\ngkiw: mainline USB console\r\n");

	d = opendir("/sys/class/udc");
	if (d) {
		tty_puts("UDC:");
		while ((de = readdir(d))) {
			if (de->d_name[0] == '.')
				continue;
			klog("gkiw: UDC %s\n", de->d_name);
			tty_printf(" %s", de->d_name);
		}
		closedir(d);
		tty_puts("\r\n");
	} else {
		tty_puts("UDC: none\r\n");
	}

	cat_to_tty("/sys/kernel/debug/devices_deferred");
}

static void handle(const char *line)
{
	if (!strcmp(line, "help")) {
		tty_puts("commands: help uname ls udc deferred i2c power reg batt reset\r\n");
	} else if (!strcmp(line, "uname")) {
		cat_to_tty("/proc/version");
	} else if (!strcmp(line, "ls")) {
		list_to_tty("/");
	} else if (!strcmp(line, "udc")) {
		list_to_tty("/sys/class/udc");
	} else if (!strcmp(line, "deferred")) {
		cat_to_tty("/sys/kernel/debug/devices_deferred");
	} else if (!strcmp(line, "i2c")) {
		list_to_tty("/sys/bus/i2c/devices");
	} else if (!strcmp(line, "power")) {
		list_to_tty("/sys/class/power_supply");
	} else if (!strcmp(line, "reg")) {
		list_to_tty("/sys/class/regulator");
	} else if (!strcmp(line, "batt")) {
		cat_to_tty("/sys/class/power_supply/bq256xx-charger/status");
		cat_to_tty("/sys/class/power_supply/bq256xx-charger/online");
		cat_to_tty("/sys/class/power_supply/bq256xx-charger/voltage_now");
		cat_to_tty("/sys/class/power_supply/bq256xx-charger/current_now");
		cat_to_tty("/sys/bus/iio/devices/iio:device0/in_voltage0_raw");
		cat_to_tty("/sys/bus/iio/devices/iio:device0/in_voltage0_scale");
	} else if (!strcmp(line, "reset")) {
		tty_puts("resetting...\r\n");
		sync();
		reboot(RB_AUTOBOOT);
	} else if (*line) {
		tty_printf("unknown: %s\r\n", line);
	}
}

static void console_loop(void)
{
	char line[128];
	int len = 0;
	char c;

	for (;;) {
		ssize_t n = read(tty, &c, 1);

		if (n < 0) {
			usleep(100000);
			continue;
		}
		if (n == 0)
			continue;
		if (c == '\r')
			continue;
		if (c == '\n') {
			line[len] = '\0';
			handle(line);
			len = 0;
			tty_puts("gkiw> ");
			continue;
		}
		write(tty, &c, 1);
		if (len < (int)sizeof(line) - 1)
			line[len++] = c;
	}
}

int main(void)
{
	int i;

	mkdir("/sys", 0755);
	mkdir("/sys/kernel", 0755);
	mkdir("/sys/kernel/debug", 0755);

	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);

	kmsg = open("/dev/kmsg", O_WRONLY);

	/* The gadget binds during device init; wait for its tty to appear. */
	for (i = 0; i < 50; i++) {
		tty = open("/dev/ttyGS0", O_RDWR | O_NONBLOCK);
		if (tty >= 0)
			break;
		usleep(100000);
	}
	if (tty < 0) {
		klog("gkiw: no /dev/ttyGS0 (%d)\n", errno);
		for (;;)
			sleep(3600);
	}

	report();
	tty_puts("gkiw> ");
	console_loop();
	return 0;
}
