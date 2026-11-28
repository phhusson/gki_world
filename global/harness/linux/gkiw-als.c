// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read the EPL259x IIO attributes from the gki_world initramfs.
 *
 *   gkiw-als [count] [delay_ms]
 *
 * The values are written to /dev/kmsg so that they show up in the boot
 * console buffer, and to stdout for completeness.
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

static int i2c_read_block(int bus, int addr, unsigned char reg,
			  unsigned char *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{ .addr = addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	struct i2c_rdwr_ioctl_data data = {
		.msgs = msgs,
		.nmsgs = 2,
	};
	char path[32];
	int fd, ret;

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	ret = ioctl(fd, I2C_RDWR, &data);
	close(fd);
	return ret == 2 ? 0 : -1;
}

static int read_attr(const char *dir, const char *attr, char *buf, size_t len)
{
	char path[256];
	int fd, n;

	snprintf(path, sizeof(path), "%s/%s", dir, attr);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return 0;
}

static int find_i2c_bus(void)
{
	char path[32];
	unsigned char id;
	int bus;

	for (bus = 0; bus < 16; bus++) {
		snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
		if (access(path, R_OK | W_OK))
			continue;
		if (!i2c_read_block(bus, 0x49, 0x21, &id, 1) && id == 0x81)
			return bus;
	}
	return -1;
}

static int find_device(char *dir, size_t len)
{
	DIR *d;
	struct dirent *de;
	char name[64];

	d = opendir("/sys/bus/iio/devices");
	if (!d)
		return -1;

	while ((de = readdir(d))) {
		snprintf(dir, len, "/sys/bus/iio/devices/%s", de->d_name);
		if (read_attr(dir, "name", name, sizeof(name)))
			continue;
		if (!strcmp(name, "epl259x")) {
			closedir(d);
			return 0;
		}
	}

	closedir(d);
	return -1;
}

int main(int argc, char **argv)
{
	char dir[256], raw[64], scale[64];
	int count = argc > 1 ? atoi(argv[1]) : 10;
	int delay_ms = argc > 2 ? atoi(argv[2]) : 200;
	int kmsg, i, bus;

	kmsg = open("/dev/kmsg", O_WRONLY);

	if (find_device(dir, sizeof(dir))) {
		dprintf(kmsg, "gkiw-als: no epl259x IIO device\n");
		return 1;
	}

	if (read_attr(dir, "in_illuminance_scale", scale, sizeof(scale)))
		strcpy(scale, "?");

	bus = find_i2c_bus();
	dprintf(kmsg, "gkiw-als: %s scale=%s i2c_bus=%d\n", dir, scale, bus);
	printf("gkiw-als: %s scale=%s i2c_bus=%d\n", dir, scale, bus);

	for (i = 0; i < count; i++) {
		unsigned char ps[5];
		char prox[64];
		int als, prox_val;

		if (read_attr(dir, "in_illuminance_raw", raw, sizeof(raw)) ||
		    read_attr(dir, "in_proximity_raw", prox, sizeof(prox))) {
			dprintf(kmsg, "gkiw-als: read failed: %s\n",
				strerror(errno));
			break;
		}
		als = atoi(raw);
		prox_val = atoi(prox);

		if (bus >= 0 &&
		    !i2c_read_block(bus, 0x49, 0x1b, ps, sizeof(ps)))
			dprintf(kmsg,
				"gkiw-als: %2d als_raw=%d lux_mlux=%d prox_raw=%d ps_status=%02x ir=%d ps=%d\n",
				i, als, als * 300, prox_val, ps[0],
				ps[1] | (ps[2] << 8), ps[3] | (ps[4] << 8));
		else
			dprintf(kmsg,
				"gkiw-als: %2d als_raw=%d lux_mlux=%d prox_raw=%d i2c read failed\n",
				i, als, als * 300, prox_val);

		usleep(delay_ms * 1000);
	}

	if (kmsg >= 0)
		close(kmsg);
	return 0;
}
