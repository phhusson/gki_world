// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal static PID 1 for initial Asus P028 (MT8163) mainline Linux bringup.
 *
 * Mounts /proc, /sys, /dev, /sys/kernel/config, records a marker and the UDC
 * list to /dev/kmsg and /dev/pmsg0 (so ramoops captures it even if USB fails),
 * configures a minimal USB configfs ACM gadget if a UDC is present, and waits.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static void log_msg(const char *msg)
{
	int fd;

	fd = open("/dev/kmsg", O_WRONLY);
	if (fd >= 0) {
		write(fd, msg, strlen(msg));
		close(fd);
	}
	fd = open("/dev/pmsg0", O_WRONLY);
	if (fd >= 0) {
		write(fd, msg, strlen(msg));
		close(fd);
	}
}

static int write_file(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_TRUNC);
	int rc;

	if (fd < 0)
		return -errno;
	rc = write(fd, val, strlen(val));
	close(fd);
	return rc < 0 ? -errno : 0;
}

static void find_udc(char *buf, size_t len)
{
	DIR *d = opendir("/sys/class/udc");
	struct dirent *de;

	buf[0] = '\0';
	if (!d)
		return;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		snprintf(buf, len, "%s", de->d_name);
		break;
	}
	closedir(d);
}

static void setup_acm_gadget(const char *udc)
{
	const char *g = "/sys/kernel/config/usb_gadget/g1";
	char path[256];

	mkdir(g, 0755);
	write_file("/sys/kernel/config/usb_gadget/g1/idVendor", "0x18d1\n");
	write_file("/sys/kernel/config/usb_gadget/g1/idProduct", "0xd001\n");
	write_file("/sys/kernel/config/usb_gadget/g1/bcdDevice", "0x0100\n");
	write_file("/sys/kernel/config/usb_gadget/g1/bcdUSB", "0x0200\n");

	mkdir("/sys/kernel/config/usb_gadget/g1/strings/0x409", 0755);
	write_file("/sys/kernel/config/usb_gadget/g1/strings/0x409/serialnumber",
		   "p028-linux\n");
	write_file("/sys/kernel/config/usb_gadget/g1/strings/0x409/manufacturer",
		   "gki_world\n");
	write_file("/sys/kernel/config/usb_gadget/g1/strings/0x409/product",
		   "Asus P028 Linux\n");

	mkdir("/sys/kernel/config/usb_gadget/g1/configs/c.1", 0755);
	mkdir("/sys/kernel/config/usb_gadget/g1/configs/c.1/strings/0x409", 0755);
	write_file("/sys/kernel/config/usb_gadget/g1/configs/c.1/strings/0x409/configuration",
		   "acm\n");
	write_file("/sys/kernel/config/usb_gadget/g1/configs/c.1/MaxPower", "500\n");

	mkdir("/sys/kernel/config/usb_gadget/g1/functions/acm.usb0", 0755);
	symlink("/sys/kernel/config/usb_gadget/g1/functions/acm.usb0",
		"/sys/kernel/config/usb_gadget/g1/configs/c.1/acm.usb0");

	snprintf(path, sizeof(path), "%s/UDC", g);
	write_file(path, udc);
}

int main(void)
{
	char udc[128];
	char line[256];
	int i;

	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);

	log_msg("gkiw-p028: PID 1 started!\n");

	for (i = 0; i < 10; i++) {
		find_udc(udc, sizeof(udc));
		if (udc[0])
			break;
		sleep(1);
	}

	snprintf(line, sizeof(line), "gkiw-p028: UDC='%s'\n", udc);
	log_msg(line);

	if (udc[0]) {
		setup_acm_gadget(udc);
		log_msg("gkiw-p028: ACM gadget bound\n");
	}

	for (;;) {
		sleep(1);
		log_msg("gkiw-p028: alive\n");
	}
}
