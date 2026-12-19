// SPDX-License-Identifier: GPL-2.0
/*
 * Reverse Wireless Charging (Qi TX / PowerShare) controller for
 * Samsung Galaxy S10e (beyond0lte): MAX77705 UNO boost + IDT P9320S (0x3b).
 *
 * Usage:
 *   qi_tx on [seconds] [vbyp_code]   Enable Qi TX (default: 30s, 5.5V = 0x05; 0s = stay on)
 *   qi_tx off                        Disable Qi TX and restore USB charger mode (0x05)
 *   qi_tx status                     Dump MAX77705 + IDT P9320S TX telemetry
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#define MAX77705_BUS		"/dev/i2c-3"	/* hsi2c45 (15d60000.i2c) */
#define MAX77705_CHG_ADDR	0x69
#define MAX77705_FG_ADDR	0x36
#define MFC_BUS			"/dev/i2c-8"	/* hsi2c46 (15d70000.i2c) */
#define MFC_ADDR		0x3b		/* IDT P9320S */

#define GPIO_WPC_EN_CHIP	4		/* gpg0-1 (active-low enable) */
#define GPIO_WPC_EN_LINE	1
#define GPIO_MST_EN_CHIP	14		/* gpg3-5 */
#define GPIO_MST_EN_LINE	5

static volatile sig_atomic_t g_stop;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int i2c_rd8(int fd, uint8_t addr, uint8_t reg, uint8_t *val)
{
	struct i2c_msg msgs[2] = {
		{ .addr = addr, .flags = 0,        .len = 1, .buf = &reg },
		{ .addr = addr, .flags = I2C_M_RD, .len = 1, .buf = val  },
	};
	struct i2c_rdwr_ioctl_data d = { .msgs = msgs, .nmsgs = 2 };
	return ioctl(fd, I2C_RDWR, &d) < 0 ? -errno : 0;
}

static int i2c_wr8(int fd, uint8_t addr, uint8_t reg, uint8_t val)
{
	uint8_t buf[2] = { reg, val };
	struct i2c_msg msg = { .addr = addr, .flags = 0, .len = 2, .buf = buf };
	struct i2c_rdwr_ioctl_data d = { .msgs = &msg, .nmsgs = 1 };
	return ioctl(fd, I2C_RDWR, &d) < 0 ? -errno : 0;
}

static int i2c_rd16_le(int fd, uint8_t addr, uint8_t reg, uint16_t *val)
{
	uint8_t b[2] = {};
	struct i2c_msg msgs[2] = {
		{ .addr = addr, .flags = 0,        .len = 1, .buf = &reg },
		{ .addr = addr, .flags = I2C_M_RD, .len = 2, .buf = b    },
	};
	struct i2c_rdwr_ioctl_data d = { .msgs = msgs, .nmsgs = 2 };
	if (ioctl(fd, I2C_RDWR, &d) < 0)
		return -errno;
	*val = (uint16_t)(b[0] | (b[1] << 8));
	return 0;
}

static int mfc_rd(int fd, uint16_t reg, uint8_t *buf, uint16_t len)
{
	uint8_t r[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
	struct i2c_msg msgs[2] = {
		{ .addr = MFC_ADDR, .flags = 0,        .len = 2,   .buf = r   },
		{ .addr = MFC_ADDR, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	struct i2c_rdwr_ioctl_data d = { .msgs = msgs, .nmsgs = 2 };
	return ioctl(fd, I2C_RDWR, &d) < 0 ? -errno : 0;
}

static int mfc_wr8(int fd, uint16_t reg, uint8_t val)
{
	uint8_t buf[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF), val };
	struct i2c_msg msg = { .addr = MFC_ADDR, .flags = 0, .len = 3, .buf = buf };
	struct i2c_rdwr_ioctl_data d = { .msgs = &msg, .nmsgs = 1 };
	return ioctl(fd, I2C_RDWR, &d) < 0 ? -errno : 0;
}

static int gpio_set_out(int chip, int line, int val)
{
	char path[32];
	snprintf(path, sizeof(path), "/dev/gpiochip%d", chip);
	int fd = open(path, O_RDWR);
	if (fd < 0)
		return -errno;
	struct gpio_v2_line_request req = {};
	req.offsets[0] = line;
	req.num_lines = 1;
	req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
	req.config.num_attrs = 1;
	req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
	req.config.attrs[0].attr.values = val ? 1 : 0;
	req.config.attrs[0].mask = 1;
	strcpy(req.consumer, "qi_tx");
	int r = ioctl(fd, GPIO_V2_GET_LINE_IOCTL, &req);
	close(fd);
	return r < 0 ? -errno : req.fd;
}

static void print_telemetry(int fd3, int fd8, const char *prefix)
{
	uint8_t b0[0x50] = {}, bd[0x10] = {}, d00 = 0, c00 = 0;
	uint16_t vbyp = 0, cur = 0;

	i2c_rd8(fd3, MAX77705_CHG_ADDR, 0xB3, &d00);
	i2c_rd8(fd3, MAX77705_CHG_ADDR, 0xB7, &c00);
	i2c_rd16_le(fd3, MAX77705_FG_ADDR, 0xB3, &vbyp);
	i2c_rd16_le(fd3, MAX77705_FG_ADDR, 0x0A, &cur);

	int r = mfc_rd(fd8, 0x0000, b0, sizeof(b0));
	if (r < 0) {
		printf("%sMAX77705 mode=0x%02x d00=0x%02x VBYP=%.2fV BAT=%.0fmA | P9320S offline\n",
		       prefix, c00 & 0x0F, d00, vbyp * 427.246e-6, (int16_t)cur * 0.15625);
		return;
	}
	mfc_rd(fd8, 0x00D0, bd, sizeof(bd));
	uint16_t chip = b0[0] | (b0[1] << 8);
	uint16_t fw   = b0[6] | (b0[7] << 8);
	uint16_t st20 = b0[0x20] | (b0[0x21] << 8);
	uint16_t vout = b0[0x44] | (b0[0x45] << 8);
	uint16_t iout = b0[0x48] | (b0[0x49] << 8);
	uint16_t fraw = bd[0x06] | (bd[0x07] << 8);
	printf("%sP9320S(0x%04x fw=0x%04x) op=0x%02x st=0x%04x%s TX_I=%umA TX_F=%ukHz TX_V=%umV | VBYP=%.2fV BAT=%.0fmA\n",
	       prefix, chip, fw, b0[0x4C], st20,
	       (st20 & 0x0800) ? " [RX_CONNECTED]" : "",
	       iout, fraw ? (60000u / fraw) : 0u, vout,
	       vbyp * 427.246e-6, (int16_t)cur * 0.15625);
	fflush(stdout);
}

static void tx_disable(int fd3, int fd8)
{
	uint8_t c00 = 0;
	mfc_wr8(fd8, 0x0069, 0x00);
	i2c_rd8(fd3, MAX77705_CHG_ADDR, 0xB7, &c00);
	i2c_wr8(fd3, MAX77705_CHG_ADDR, 0xB7, (c00 & ~0x0F) | 0x05);
}

int main(int argc, char **argv)
{
	const char *cmd = (argc > 1) ? argv[1] : "status";
	int fd3 = open(MAX77705_BUS, O_RDWR);
	int fd8 = open(MFC_BUS, O_RDWR);
	if (fd3 < 0 || fd8 < 0) {
		perror("open i2c");
		return 1;
	}

	if (strcmp(cmd, "status") == 0) {
		print_telemetry(fd3, fd8, "");
		return 0;
	}
	if (strcmp(cmd, "off") == 0) {
		tx_disable(fd3, fd8);
		usleep(100000);
		print_telemetry(fd3, fd8, "OFF: ");
		return 0;
	}
	if (strcmp(cmd, "on") == 0) {
		int secs = (argc > 2) ? atoi(argv[2]) : 10;
		int vset = (argc > 3) ? (int)strtol(argv[3], NULL, 0) : 0x05; /* 5.5V */
		signal(SIGINT, on_sig);
		signal(SIGTERM, on_sig);

		int fd_wpc = gpio_set_out(GPIO_WPC_EN_CHIP, GPIO_WPC_EN_LINE, 0);
		int fd_mst = gpio_set_out(GPIO_MST_EN_CHIP, GPIO_MST_EN_LINE, 0);

		uint8_t c00 = 0, c02 = 0, c06 = 0, c07 = 0;
		i2c_rd8(fd3, MAX77705_CHG_ADDR, 0xB7, &c00);
		i2c_rd8(fd3, MAX77705_CHG_ADDR, 0xB9, &c02);
		i2c_rd8(fd3, MAX77705_CHG_ADDR, 0xBD, &c06);
		i2c_rd8(fd3, MAX77705_CHG_ADDR, 0xBE, &c07);

		/* Power-cycle WCIN -> enable MAX77705 UNO boost (MODE = 0x08) */
		i2c_wr8(fd3, MAX77705_CHG_ADDR, 0xB7, (c00 & ~0x0F) | 0x05);
		usleep(200000);
		i2c_wr8(fd3, MAX77705_CHG_ADDR, 0xBD, (c06 & ~0x0C) | 0x0C);	/* unlock CHGPROT */
		i2c_wr8(fd3, MAX77705_CHG_ADDR, 0xB9, (c02 & ~0xC0) | (2 << 6)); /* 1200 mA */
		i2c_wr8(fd3, MAX77705_CHG_ADDR, 0xC2, (uint8_t)vset);		/* VBYPSET */
		i2c_wr8(fd3, MAX77705_CHG_ADDR, 0xBE, c07 & ~0x04);		/* FMBST = 0 */
		i2c_wr8(fd3, MAX77705_CHG_ADDR, 0xB7, (c00 & ~0x0F) | 0x08);	/* UNO ON */
		usleep(250000);

		/* Samsung mfc_set_tx_power + mfc_wpc_tx_isr_work TX-ON sequence */
		mfc_wr8(fd8, 0x00D3, 0x4C); /* TX min op freq */
		mfc_wr8(fd8, 0x0069, 0x03); /* TX-ON Mode */

		if (secs == 0) {
			usleep(500000);
			print_telemetry(fd3, fd8, "TX ON: ");
		} else {
			for (int t = 0; t < secs * 2 && !g_stop; t++) {
				char pfx[16];
				usleep(500000);
				snprintf(pfx, sizeof(pfx), "t=%2d.%ds ", (t + 1) / 2, ((t + 1) % 2) * 5);
				print_telemetry(fd3, fd8, pfx);
			}
			tx_disable(fd3, fd8);
		}
		if (fd_wpc >= 0) close(fd_wpc);
		if (fd_mst >= 0) close(fd_mst);
		return 0;
	}

	fprintf(stderr, "Usage: %s [on [secs] [vbyp_code] | off | status]\n", argv[0]);
	return 1;
}
