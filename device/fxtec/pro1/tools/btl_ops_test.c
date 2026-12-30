#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/types.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../../../motorola/olson/tools/qseecom_tee.h"

/* Exact 300-byte fingerprint_chip_parmas_t for BF3582P (0x5783, r3d != 0) */
static const uint32_t fp_chip_params_3582p[75] = {
	0x40130034, 0x382b0013, 0x00115810, 0x00230612, 0x00254524, 0x7b1b0526, 0x901d7b1c, 0x2e31901e,
	0x01173332, 0xb339e12d, 0x0000713d, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x7b7b0801, 0x585c332e, 0x00000022, 0x00000190, 0x0000003c, 0x00000050, 0x00000015,
	0x00000001, 0x00005783, 0x0000000e, 0x0000000e, 0x0000000e, 0x00000001, 0x00000001, 0x00000001,
	0x00000000, 0x00000005, 0x00000008, 0x322e3276, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x35334642, 0x00503238, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000,
};

static int req_line(int gfd, __u32 offset, __u64 flags, int val, const char *lbl)
{
	struct gpio_v2_line_request r = {0};
	r.offsets[0] = offset; r.num_lines = 1; r.config.flags = flags;
	if (flags & GPIO_V2_LINE_FLAG_OUTPUT) {
		r.config.num_attrs = 1; r.config.attrs[0].mask = 1;
		r.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
		r.config.attrs[0].attr.values = val ? 1 : 0;
	}
	strncpy(r.consumer, lbl, sizeof(r.consumer) - 1);
	if (ioctl(gfd, GPIO_V2_GET_LINE_IOCTL, &r) < 0) {
		fprintf(stderr, "req %s(%u): %s\n", lbl, offset, strerror(errno));
		return -1;
	}
	return r.fd;
}

static int get_irq(int irq_fd)
{
	struct gpio_v2_line_values iv = {.mask = 1};
	if (ioctl(irq_fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &iv) < 0)
		return -1;
	return (int)iv.bits;
}

static int send_cmd(struct qsee_tee_session *s, uint32_t *req, size_t rlen,
		    uint32_t *rsp, const char *lbl)
{
	int ret = qsee_tee_invoke(s, req, (uint32_t)rlen, rsp, (uint32_t)rlen);
	printf("[%s] ret=%d errno=%d", lbl, ret, ret ? errno : 0);
	if (ret == 0) {
		printf(" rsp:");
		for (size_t i = 0; i < 8 && i < rlen / 4; i++)
			printf(" [%zu]=0x%08x", i, rsp[i]);
	}
	printf("\n");
	return ret;
}

int main(int argc, char **argv)
{
	const char *app_name = argc > 1 ? argv[1] : "fingerprint";
	int poll_irq = (argc > 2 && strcmp(argv[2], "--irq") == 0);
	int gfd = open("/dev/gpiochip0", O_RDWR);
	if (gfd < 0) { perror("open gpiochip0"); return 1; }

	int pwr = req_line(gfd, 25, GPIO_V2_LINE_FLAG_OUTPUT, 1, "btl_pwr");
	int rst = req_line(gfd, 7, GPIO_V2_LINE_FLAG_OUTPUT, 0, "btl_rst");
	int irq = req_line(gfd, 126, GPIO_V2_LINE_FLAG_INPUT, 0, "btl_irq");
	if (pwr < 0 || rst < 0 || irq < 0) return 1;

	usleep(20000);
	struct gpio_v2_line_values v = {.bits = 1, .mask = 1};
	ioctl(rst, GPIO_V2_LINE_SET_VALUES_IOCTL, &v);
	usleep(50000);

	struct qsee_tee_session sess;
	if (qsee_tee_open_by_name(NULL, app_name, &sess) < 0) {
		fprintf(stderr, "open /dev/tee0 (%s): %s\n", app_name, strerror(errno));
		return 1;
	}
	printf("opened %s via /dev/tee0: session=%u app_id=%u\n",
	       app_name, sess.session, sess.app_id);

	uint32_t req[80] = {0}, rsp[80] = {0};

	/* 1. SPI params (1, 0xe0) */
	req[0] = 1; req[1] = 0xe0; req[3] = 5; req[4] = 8;
	send_cmd(&sess, req, 64, rsp, "SPI_PARAMS");
	usleep(50000);

	/* 2. Chip ID (1, 0xd9) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd9;
	send_cmd(&sess, req, 64, rsp, "GET_CHIPID");
	printf("chip_id=0x%x\n", rsp[3]);

	/* 3. Transfer chip params (1, 0xdc), 320 bytes */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xdc;
	memcpy(&req[3], fp_chip_params_3582p, sizeof(fp_chip_params_3582p));
	send_cmd(&sess, req, 320, rsp, "CHIP_PARAMS");

	/* 4. Init dev (1, 0xd4) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd4;
	send_cmd(&sess, req, 64, rsp, "INIT_DEV");
	printf("after INIT_DEV: irq(126)=%d\n", get_irq(irq));

	/* 5. Read key registers (1, 0xcf) */
	uint32_t regs[] = {0x10, 0x1b, 0x1c, 0x31, 0x32, 0x34, 0x36, 0x37, 0x3d};
	for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		char lbl[32];
		memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
		req[0] = 1; req[1] = 0xcf; req[4] = regs[i];
		snprintf(lbl, sizeof(lbl), "READ_REG 0x%02x", regs[i]);
		if (send_cmd(&sess, req, 64, rsp, lbl) == 0)
			printf("  reg[0x%02x] status=0x%x val=0x%x\n", regs[i], rsp[2], rsp[5]);
	}

	/* 6. Set interrupt mode (1, 0xcb) with intdacp=0x7b */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xcb; req[3] = 0x7b; req[4] = 1;
	send_cmd(&sess, req, 64, rsp, "SET_INT_MODE 0x7b");
	printf("after SET_INT_MODE(0x7b): irq(126)=%d\n", get_irq(irq));

	if (poll_irq) {
		int last = get_irq(irq);
		printf("polling irq(126) for 10s (initial=%d)...\n", last);
		for (int i = 0; i < 200; i++) {
			int cur = get_irq(irq);
			if (cur != last) {
				printf("  t=%dms: irq(126) %d -> %d\n", i * 50, last, cur);
				last = cur;
			}
			usleep(50000);
		}
	}

	qsee_tee_close(&sess);
	close(irq); close(rst); close(pwr); close(gfd);
	return 0;
}
