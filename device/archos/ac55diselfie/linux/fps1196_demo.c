/*
 * Userspace capture demo for CDFinger / Coretek FPS1196 fingerprint sensor
 * on Archos 55 Diamond Selfie (MSM8937, blsp1_spi1 / /dev/spidev0.0).
 *
 * Protocol (verified against stock kernel driver fb00/fb01 ioctls):
 *   - SPI mode 0, 8 bpw
 *   - Power on: en=GPIO12 high, rst=GPIO13 high
 *   - Init (fb00): {0x0c} x2, {0x18}, {0x21, 0x66, 0x66, 0xb5, 0x00, agc, 0x70} x2
 *     (agc=0xf4 for image capture, 0xfa for key-detect; expects rx[6] == 0x70)
 *   - Capture (fb01): 0x3000-byte full-duplex transfer at 9.6 MHz,
 *     tx[0] = 0x90, tx[1..] = 0x66, delay_usecs = 5
 *   - Frame: 96 row packets of 0xaa <row 0..95> <112 pixels>
 *
 * Usage: fps1196_demo [out.pgm] [agc_hex] [speed_hz] [watch_sec]
 */

#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/spi/spidev.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define IMG_W		112
#define IMG_H		96
#define ROW_PKT_LEN	(2 + IMG_W)
#define CAP_LEN		0x3000

#define TLMM_GPIO_EN	12
#define TLMM_GPIO_RST	13
#define TLMM_GPIO_IRQ	45

static int gpio_req_out(int chipfd, uint32_t line, int val)
{
	struct gpio_v2_line_request req;

	memset(&req, 0, sizeof(req));
	req.offsets[0] = line;
	req.num_lines = 1;
	req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
	req.config.num_attrs = 1;
	req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
	req.config.attrs[0].attr.values = val ? 1 : 0;
	req.config.attrs[0].mask = 1;
	strncpy(req.consumer, "fps1196_demo", sizeof(req.consumer) - 1);
	if (ioctl(chipfd, GPIO_V2_GET_LINE_IOCTL, &req) < 0) {
		perror("GPIO_V2_GET_LINE_IOCTL out");
		return -1;
	}
	return req.fd;
}

static int gpio_req_in(int chipfd, uint32_t line)
{
	struct gpio_v2_line_request req;

	memset(&req, 0, sizeof(req));
	req.offsets[0] = line;
	req.num_lines = 1;
	req.config.flags = GPIO_V2_LINE_FLAG_INPUT;
	strncpy(req.consumer, "fps1196_demo", sizeof(req.consumer) - 1);
	if (ioctl(chipfd, GPIO_V2_GET_LINE_IOCTL, &req) < 0) {
		perror("GPIO_V2_GET_LINE_IOCTL in");
		return -1;
	}
	return req.fd;
}

static void gpio_set(int linefd, int val)
{
	struct gpio_v2_line_values lv = { .bits = val ? 1 : 0, .mask = 1 };

	ioctl(linefd, GPIO_V2_LINE_SET_VALUES_IOCTL, &lv);
}

static int gpio_get(int linefd)
{
	struct gpio_v2_line_values lv = { .mask = 1 };

	if (ioctl(linefd, GPIO_V2_LINE_GET_VALUES_IOCTL, &lv) < 0)
		return -1;
	return (int)(lv.bits & 1);
}

static int spi_xfer(int fd, const uint8_t *tx, uint8_t *rx, size_t len, uint32_t speed)
{
	struct spi_ioc_transfer tr = {
		.tx_buf = (uintptr_t)tx,
		.rx_buf = (uintptr_t)rx,
		.len = len,
		.speed_hz = speed,
		.bits_per_word = 8,
		.delay_usecs = 5,
	};
	return ioctl(fd, SPI_IOC_MESSAGE(1), &tr);
}

static int do_init(int sfd, uint8_t agc, uint32_t spd)
{
	uint8_t c0c = 0x0c, c18 = 0x18, rx1 = 0;
	uint8_t cmd[7] = { 0x21, 0x66, 0x66, 0xb5, 0x00, agc, 0x70 };
	uint8_t rx7a[7] = { 0 }, rx7b[7] = { 0 };

	spi_xfer(sfd, &c0c, &rx1, 1, spd);
	spi_xfer(sfd, &c0c, &rx1, 1, spd);
	spi_xfer(sfd, &c18, &rx1, 1, spd);
	spi_xfer(sfd, cmd, rx7a, 7, spd);
	spi_xfer(sfd, cmd, rx7b, 7, spd);
	printf("init rx7a: %02x %02x %02x %02x %02x %02x %02x | rx7b: %02x %02x %02x %02x %02x %02x %02x\n",
	       rx7a[0], rx7a[1], rx7a[2], rx7a[3], rx7a[4], rx7a[5], rx7a[6],
	       rx7b[0], rx7b[1], rx7b[2], rx7b[3], rx7b[4], rx7b[5], rx7b[6]);
	return rx7b[6];
}

static int decode_frame(const uint8_t *rx, uint8_t img[IMG_H][IMG_W],
			int have_row[IMG_H])
{
	int rows = 0;

	memset(img, 0, IMG_H * IMG_W);
	memset(have_row, 0, IMG_H * sizeof(int));
	for (size_t i = 0; i + ROW_PKT_LEN <= CAP_LEN; i++) {
		if (rx[i] == 0xaa && rx[i + 1] < IMG_H) {
			uint8_t row = rx[i + 1];

			memcpy(img[row], rx + i + 2, IMG_W);
			if (!have_row[row]) {
				have_row[row] = 1;
				rows++;
			}
			i += ROW_PKT_LEN - 1;
		}
	}
	return rows;
}

static int save_pgm(const char *path, const uint8_t img[IMG_H][IMG_W])
{
	FILE *f = fopen(path, "wb");

	if (!f)
		return -1;
	fprintf(f, "P5\n%d %d\n255\n", IMG_W, IMG_H);
	fwrite(img, 1, IMG_W * IMG_H, f);
	fclose(f);
	return 0;
}

int main(int argc, char **argv)
{
	const char *out = argc > 1 ? argv[1] : "/tmp/fp.pgm";
	uint8_t agc = argc > 2 ? (uint8_t)strtoul(argv[2], NULL, 16) : 0xf4;
	uint32_t spd = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 10) : 9600000;
	int watch_sec = argc > 4 ? atoi(argv[4]) : 12;

	int gfd = open("/dev/gpiochip0", O_RDONLY);
	if (gfd < 0) {
		perror("open /dev/gpiochip0");
		return 1;
	}
	int en_fd = gpio_req_out(gfd, TLMM_GPIO_EN, 0);
	int rst_fd = gpio_req_out(gfd, TLMM_GPIO_RST, 0);
	int irq_fd = gpio_req_in(gfd, TLMM_GPIO_IRQ);
	usleep(200000);
	gpio_set(en_fd, 1);
	usleep(100000);
	gpio_set(rst_fd, 1);
	usleep(100000);

	int sfd = open("/dev/spidev0.0", O_RDWR);
	if (sfd < 0) {
		perror("open /dev/spidev0.0");
		return 1;
	}
	uint8_t mode = SPI_MODE_0, bpw = 8;
	ioctl(sfd, SPI_IOC_WR_MODE, &mode);
	ioctl(sfd, SPI_IOC_WR_BITS_PER_WORD, &bpw);
	ioctl(sfd, SPI_IOC_WR_MAX_SPEED_HZ, &spd);

	uint8_t *tx = malloc(CAP_LEN), *rx = calloc(1, CAP_LEN);
	tx[0] = 0x90;
	memset(tx + 1, 0x66, CAP_LEN - 1);

	printf("FPS1196 capture: agc=0x%02x speed=%u irq45=%d (%ds)\n",
	       agc, spd, gpio_get(irq_fd), watch_sec);
	fflush(stdout);

	do_init(sfd, agc, 1000000);

	uint8_t img[IMG_H][IMG_W];
	int have_row[IMG_H];
	int best_lt = -1, prev_irq = gpio_get(irq_fd);
	int ticks = watch_sec * 5; /* 200 ms per tick */

	for (int t = 0; t < ticks; t++) {
		int irq = gpio_get(irq_fd);
		if (irq != prev_irq) {
			printf(">>> IRQ45 %d -> %d (t=%.1fs)\n", prev_irq, irq, t * 0.2);
			prev_irq = irq;
		}
		memset(rx, 0, CAP_LEN);
		int ret = spi_xfer(sfd, tx, rx, CAP_LEN, spd);
		if (ret < 0) {
			perror("spi_xfer capture");
			break;
		}
		int rows = decode_frame(rx, img, have_row);
		int count = 0, lt_fe = 0;
		uint8_t mn = 255, mx = 0;
		double sum = 0, sq = 0;
		for (int y = 0; y < IMG_H; y++) {
			if (!have_row[y])
				continue;
			for (int x = 0; x < IMG_W; x++) {
				uint8_t p = img[y][x];
				if (p < mn) mn = p;
				if (p > mx) mx = p;
				if (p < 0xfe) lt_fe++;
				sum += p;
				sq += (double)p * p;
				count++;
			}
		}
		if (t % 5 == 0 || lt_fe > 0) {
			double mean = count ? sum / count : 0;
			double var = count ? sq / count - mean * mean : 0;
			printf("  t=%4.1fs irq45=%d rows=%2d px<0xfe=%5d min=%3u max=%3u mean=%5.1f std=%4.1f\n",
			       t * 0.2, irq, rows, lt_fe,
			       count ? mn : 0, count ? mx : 0, mean, var > 0 ? sqrt(var) : 0.0);
			fflush(stdout);
		}
		if (rows > 0 && lt_fe > best_lt) {
			best_lt = lt_fe;
			save_pgm(out, img);
		}
		usleep(200000);
	}

	free(tx);
	free(rx);
	close(sfd);
	close(irq_fd);
	close(rst_fd);
	close(en_fd);
	close(gfd);
	return 0;
}
