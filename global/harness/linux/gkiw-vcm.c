// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny DW9714 VCM focus control for the gki_world bringup initramfs.
 *
 * The dw9714 driver has no V4L2 bridge on this board, so its subdev device
 * node is not exposed.  Drive the 10-bit DAC directly instead: the DW9714
 * takes a big-endian 16-bit word with the value in bits 15..4 and the slew
 * control in bits 3..0.
 *
 *   gkiw-vcm [position] [hold_ms]
 *   gkiw-vcm --sweep [hold_ms]
 *
 * Position 0 is the lens rest position, 1023 the closest focus.  The bus
 * and address default to i2c-1 / 0x0c and can be overridden with
 * GKIW_VCM_BUS and GKIW_VCM_ADDR.
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int bus = 1;
static int addr = 0x0c;

static void set_power(const char *state)
{
	char path[64];
	ssize_t ret;
	int fd;

	snprintf(path, sizeof(path),
		 "/sys/bus/i2c/devices/%d-%04x/power/control", bus, addr);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return;
	ret = write(fd, state, strlen(state));
	(void)ret;
	close(fd);
}

static int write_focus(int fd, int value)
{
	unsigned char buf[2];
	unsigned int word = (value & 0x3ff) << 4;
	struct i2c_msg msg = { .addr = addr, .flags = 0, .len = 2, .buf = buf };

	buf[0] = (word >> 8) & 0xff;
	buf[1] = word & 0xff;

	if (ioctl(fd, I2C_RDWR, &(struct i2c_rdwr_ioctl_data){
			.msgs = &msg, .nmsgs = 1 }) < 0) {
		fprintf(stderr, "focus %d: %s\n", value, strerror(errno));
		return -1;
	}
	printf("focus=%d\n", value);
	return 0;
}

int main(int argc, char **argv)
{
	static const int sweep_pos[] = { 0, 256, 512, 768, 1023, 0 };
	int pos = 512, hold_ms = 1000, fd, sweep = 0;
	char path[32];
	unsigned int i;

	if (getenv("GKIW_VCM_BUS"))
		bus = atoi(getenv("GKIW_VCM_BUS"));
	if (getenv("GKIW_VCM_ADDR"))
		addr = strtol(getenv("GKIW_VCM_ADDR"), NULL, 0);

	if (argc > 1 && !strcmp(argv[1], "--sweep")) {
		sweep = 1;
		if (argc > 2)
			hold_ms = atoi(argv[2]);
	} else {
		if (argc > 1)
			pos = atoi(argv[1]);
		if (argc > 2)
			hold_ms = atoi(argv[2]);
	}

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return 1;
	}

	set_power("on");
	usleep(50 * 1000);

	if (sweep) {
		for (i = 0; i < sizeof(sweep_pos) / sizeof(sweep_pos[0]); i++) {
			if (write_focus(fd, sweep_pos[i]))
				break;
			usleep(hold_ms * 1000);
		}
	} else {
		if (write_focus(fd, pos)) {
			close(fd);
			return 1;
		}
		usleep(hold_ms * 1000);
	}

	close(fd);
	set_power("auto");
	return 0;
}
