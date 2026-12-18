// SPDX-License-Identifier: GPL-2.0-only
/*
 * i2cscan -- minimal I2C bus bring-up helper for the gkiw initramfs.
 *
 *   i2cscan -l                      list adapters and their device symlinks
 *   i2cscan <bus>                   scan 0x03-0x77, print acknowledging addrs
 *   i2cscan read <bus> <addr> <reg> <len>
 *                                   read len bytes from reg via I2C_RDWR
 *                                   (register write + repeated-start read)
 *
 * Probing is read-only: one 1-byte read per address (the i2cdetect
 * "quick" technique).  Used to find and identify I2C peripherals that
 * the board's device tree does not describe (e.g. sensors the stock
 * kernel probes outside the DT).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int open_bus(int bus)
{
	char path[32];
	int fd;

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0)
		fprintf(stderr, "cannot open %s: %s\n", path, strerror(errno));
	return fd;
}

static void list_adapters(void)
{
	DIR *d = opendir("/sys/class/i2c-dev");
	struct dirent *e;

	if (!d) {
		fprintf(stderr, "no /sys/class/i2c-dev: %s\n", strerror(errno));
		exit(1);
	}
	while ((e = readdir(d))) {
		char devpath[128], target[256];
		ssize_t n;

		if (strncmp(e->d_name, "i2c-", 4))
			continue;
		snprintf(devpath, sizeof(devpath),
			 "/sys/class/i2c-dev/%s/device", e->d_name);
		n = readlink(devpath, target, sizeof(target) - 1);
		if (n < 0)
			snprintf(target, sizeof(target), "?");
		else
			target[n] = '\0';
		printf("%s -> %s\n", e->d_name, target);
	}
	closedir(d);
}

static int do_read(int bus, int addr, int reg, int len, int wide)
{
	struct i2c_msg msgs[2];
	struct i2c_rdwr_ioctl_data xfer;
	unsigned char regbuf[2];
	unsigned char buf[64];
	int fd = open_bus(bus);
	int i, nreg = wide ? 2 : 1;

	if (fd < 0)
		return 1;
	if (len <= 0)
		len = 1;
	if (len > (int)sizeof(buf))
		len = (int)sizeof(buf);

	/* Register write + repeated-start read (most sensors latch the
	 * register pointer; the RDWR path gives a proper repeated start
	 * on adapters that support it).  wide=1 writes a 16-bit
	 * big-endian register address (Goodix-style parts). */
	if (wide) {
		regbuf[0] = (unsigned char)(reg >> 8);
		regbuf[1] = (unsigned char)(reg & 0xff);
	} else {
		regbuf[0] = (unsigned char)reg;
	}
	msgs[0].addr = (u_int16_t)addr;
	msgs[0].flags = 0;
	msgs[0].len = (u_int16_t)nreg;
	msgs[0].buf = regbuf;
	msgs[1].addr = (u_int16_t)addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = (u_int16_t)len;
	msgs[1].buf = buf;
	xfer.msgs = msgs;
	xfer.nmsgs = 2;
	if (ioctl(fd, I2C_RDWR, &xfer) < 0) {
		fprintf(stderr, "i2c_RDWR%s bus %d addr %02x reg %04x: %s\n",
			wide ? "16" : "", bus, addr, reg, strerror(errno));
		return 1;
	}
	for (i = 0; i < len; i++)
		printf("%s%02x", i ? " " : "", buf[i]);
	printf("\n");
	return 0;
}

static int do_scan(int bus)
{
	int fd = open_bus(bus);
	int addr, acked = 0;

	if (fd < 0)
		return 1;
	printf("i2c-%d: ", bus);
	for (addr = 0x03; addr <= 0x77; addr++) {
		unsigned char byte;

		if (ioctl(fd, I2C_SLAVE, addr) < 0)
			continue;
		if (read(fd, &byte, 1) == 1) {
			printf("%02x ", addr);
			acked++;
		}
	}
	printf("\n(%d device(s))\n", acked);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "-l")) {
		list_adapters();
		return 0;
	}
	if (argc == 6 && !strcmp(argv[1], "read"))
		return do_read(atoi(argv[2]), (int)strtol(argv[3], NULL, 16),
			       (int)strtol(argv[4], NULL, 16), atoi(argv[5]),
			       0);
	if (argc == 6 && !strcmp(argv[1], "readw"))
		return do_read(atoi(argv[2]), (int)strtol(argv[3], NULL, 16),
			       (int)strtol(argv[4], NULL, 16), atoi(argv[5]),
			       1);
	if (argc == 2)
		return do_scan(atoi(argv[1]));
	fprintf(stderr,
		"usage:\n"
		"  i2cscan -l\n"
		"  i2cscan <bus>\n"
		"  i2cscan read <bus> <addr-hex> <reg-hex> <len>\n"
		"  i2cscan readw <bus> <addr-hex> <reg16-hex> <len>\n");
	return 1;
}