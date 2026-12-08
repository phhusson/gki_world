// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny I2C probe for the gki_world bringup initramfs.
 *
 *   gkiw-i2c <bus> <addr> <reg> [len]
 *   gkiw-i2c <bus> <addr> w <reg> <value>
 *   gkiw-i2c <bus> <addr> raw <byte> [byte...]
 *   gkiw-i2c <bus> <addr> r16 <reg> [len]    (16-bit register read)
 *   gkiw-i2c <bus> <addr> s <reg>          (SMBus word read)
 *   gkiw-i2c <bus> <addr> sw <reg> <value> (SMBus word write)
 *   gkiw-i2c <bus> scan [first] [last]     (probe addresses, default 0x03-0x77)
 *
 * Prints the bytes read (or the write result) in hex.
 *
 * Note: the SMBus ioctl path can wedge the i2c-qup adapter (observed on the
 * EM3071x bus); prefer plain 2-byte reads for devices that need word reads.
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

int main(int argc, char **argv)
{
	unsigned char buf[64];
	char path[32];
	int bus, addr, reg, len, fd, i, n;

	if (argc < 4 && !(argc >= 3 && !strcmp(argv[2], "scan"))) {
		fprintf(stderr, "usage: %s <bus> <addr> <reg> [len]\n", argv[0]);
		fprintf(stderr, "       %s <bus> <addr> w <reg> <value>\n", argv[0]);
		fprintf(stderr, "       %s <bus> scan [first] [last]\n", argv[0]);
		return 1;
	}

	bus = atoi(argv[1]);
	addr = strtol(argv[2], NULL, 0);

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return 1;
	}

	if (!strcmp(argv[2], "scan")) {
		int first = argc > 3 ? strtol(argv[3], NULL, 0) : 0x03;
		int last = argc > 4 ? strtol(argv[4], NULL, 0) : 0x77;
		char namepath[64], name[64] = "?";
		FILE *f;

		snprintf(namepath, sizeof(namepath),
			 "/sys/class/i2c-dev/i2c-%d/name", bus);
		f = fopen(namepath, "r");
		if (f) {
			if (fgets(name, sizeof(name), f)) {
				char *nl = strchr(name, '\n');

				if (nl)
					*nl = '\0';
			}
			fclose(f);
		}
		printf("bus %d (%s):", bus, name);
		for (addr = first; addr <= last; addr++) {
			unsigned char reg = 0, val;
			struct i2c_msg msgs[2] = {
				{ .addr = addr, .flags = 0, .len = 1, .buf = &reg },
				{ .addr = addr, .flags = I2C_M_RD, .len = 1,
				  .buf = &val },
			};

			if (ioctl(fd, I2C_RDWR,
				  &(struct i2c_rdwr_ioctl_data){
					  .msgs = msgs, .nmsgs = 2 }) == 2)
				printf(" 0x%02x", addr);
		}
		printf("\n");
		return 0;
	}

	if (!strcmp(argv[3], "s") || !strcmp(argv[3], "sw")) {
		union i2c_smbus_data data;
		struct i2c_smbus_ioctl_data args;
		int read = !strcmp(argv[3], "s");

		reg = strtol(argv[4], NULL, 0);
		if (!read)
			data.word = strtol(argv[5], NULL, 0);
		args.read_write = read ? I2C_SMBUS_READ : I2C_SMBUS_WRITE;
		args.command = reg;
		args.size = I2C_SMBUS_WORD_DATA;
		args.data = &data;
		n = ioctl(fd, I2C_SMBUS, &args);
		if (n < 0) {
			fprintf(stderr, "smbus %#x: %s\n", reg,
				strerror(errno));
			return 1;
		}
		if (read)
			printf("%#04x: %04x\n", reg, data.word);
		else
			printf("swrite %#x=%#x: ok\n", reg, data.word);
		return 0;
	}

	if (!strcmp(argv[3], "w")) {
		struct i2c_msg msg = { .addr = addr, .flags = 0, .len = 2 };

		reg = strtol(argv[4], NULL, 0);
		buf[0] = reg;
		buf[1] = strtol(argv[5], NULL, 0);
		msg.buf = buf;
		n = ioctl(fd, I2C_RDWR, &(struct i2c_rdwr_ioctl_data){
			.msgs = &msg, .nmsgs = 1 });
		printf("write %#x=%#x: %d (%s)\n", reg, buf[1], n,
		       n < 0 ? strerror(errno) : "ok");
		return n < 0 ? 1 : 0;
	}

	if (!strcmp(argv[3], "raw")) {
		struct i2c_msg msg = { .addr = addr, .flags = 0, .buf = buf };
		int i, count = argc - 4;

		if (count < 1 || count > (int)sizeof(buf)) {
			fprintf(stderr, "bad raw length %d\n", count);
			return 1;
		}
		for (i = 0; i < count; i++)
			buf[i] = strtol(argv[4 + i], NULL, 0);
		msg.len = count;
		n = ioctl(fd, I2C_RDWR, &(struct i2c_rdwr_ioctl_data){
			.msgs = &msg, .nmsgs = 1 });
		printf("raw write (%d bytes): %d (%s)\n", count, n,
		       n < 0 ? strerror(errno) : "ok");
		return n < 0 ? 1 : 0;
	}

	if (!strcmp(argv[3], "r16")) {
		unsigned char rbuf[64];
		struct i2c_msg msgs[2];

		reg = strtol(argv[4], NULL, 0);
		len = argc > 5 ? atoi(argv[5]) : 1;
		if (len < 1 || len > (int)sizeof(rbuf)) {
			fprintf(stderr, "bad length %d\n", len);
			return 1;
		}
		buf[0] = (reg >> 8) & 0xff;
		buf[1] = reg & 0xff;
		msgs[0] = (struct i2c_msg){ .addr = addr, .flags = 0,
					    .len = 2, .buf = buf };
		msgs[1] = (struct i2c_msg){ .addr = addr, .flags = I2C_M_RD,
					    .len = len, .buf = rbuf };
		n = ioctl(fd, I2C_RDWR, &(struct i2c_rdwr_ioctl_data){
			.msgs = msgs, .nmsgs = 2 });
		if (n < 0) {
			fprintf(stderr, "r16 %#06x: %s\n", reg,
				strerror(errno));
			return 1;
		}
		printf("%#06x:", reg);
		for (i = 0; i < len; i++)
			printf(" %02x", rbuf[i]);
		printf("\n");
		return 0;
	}

	reg = strtol(argv[3], NULL, 0);
	len = argc > 4 ? atoi(argv[4]) : 1;
	if (len < 1 || len > (int)sizeof(buf)) {
		fprintf(stderr, "bad length %d\n", len);
		return 1;
	}

	{
		struct i2c_msg msgs[2] = {
			{ .addr = addr, .flags = 0, .len = 1, .buf = buf },
			{ .addr = addr, .flags = I2C_M_RD, .len = len, .buf = buf },
		};

		buf[0] = reg;
		n = ioctl(fd, I2C_RDWR, &(struct i2c_rdwr_ioctl_data){
			.msgs = msgs, .nmsgs = 2 });
		if (n < 0) {
			fprintf(stderr, "read %#x: %s\n", reg, strerror(errno));
			return 1;
		}
	}

	printf("%#04x:", reg);
	for (i = 0; i < len; i++)
		printf(" %02x", buf[i]);
	printf("\n");

	return 0;
}
