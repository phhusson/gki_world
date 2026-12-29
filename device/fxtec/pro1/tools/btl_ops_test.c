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

struct qseecom_ioc_app_send {
	__u32 app_id;
	__u32 req_len;
	__u32 rsp_len;
	__u32 _pad;
	__u64 req_ptr;
	__u64 rsp_ptr;
};
#define QSEECOM_IOC_APP_SEND	_IOWR('Q', 4, struct qseecom_ioc_app_send)

/* Exact btl_chip_parmas_t from libBtlFpHal.so @ 0x381b8 (300 bytes) */
static const uint32_t chip_params[75] = {
	0x00000000, 0x00000000, 0xaaaa3b03, 0x484c4860, 0x00000014, 0x0000012c, 0x00000050, 0x00000050,
	0x00000000, 0x00000002, 0x00000000, 0x0000001e, 0x00000018, 0x00000000, 0x00000050, 0x00000000,
	0x00000023, 0x0000000f, 0x0000000e, 0x00000001, 0x00000001, 0x00000005, 0x00000008, 0x00000032,
	0x00000000, 0x0000001e, 0x0000000e, 0x0000000e, 0x00000005, 0x00000001, 0x00000001, 0x00000001,
	0x00000050, 0x00000032, 0x00000003, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000,
	0x00000000, 0x00000001, 0x00000000, 0x00000000, 0x00000005, 0x00000008, 0x00000000, 0x00000000,
	0x00000001, 0x00000002, 0x000003ec, 0x000003ed, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x000000c8, 0x00000320, 0x00000000,
	0x00000000, 0x00000000, 0x00000000,
};

static int req_line(int gfd, __u32 offset, __u64 flags, int val, const char *lbl)
{
	struct gpio_v2_line_request r = {0};
	r.offsets[0] = offset;
	r.num_lines = 1;
	r.config.flags = flags;
	if (flags & GPIO_V2_LINE_FLAG_OUTPUT) {
		r.config.num_attrs = 1;
		r.config.attrs[0].mask = 1;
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

static int send_cmd(int qfd, __u32 app_id, uint32_t *req, size_t rlen, uint32_t *rsp, const char *lbl)
{
	struct qseecom_ioc_app_send s = {
		.app_id = app_id,
		.req_len = rlen,
		.rsp_len = rlen,
		.req_ptr = (uintptr_t)req,
		.rsp_ptr = (uintptr_t)rsp,
	};
	int ret = ioctl(qfd, QSEECOM_IOC_APP_SEND, &s);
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
	__u32 app_id = argc > 1 ? (__u32)strtoul(argv[1], NULL, 0) : 131074;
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

	int qfd = open("/dev/qseecom", O_RDWR);
	if (qfd < 0) { perror("open /dev/qseecom"); return 1; }

	uint32_t req[80] = {0}, rsp[80] = {0};

	/* 1. SPI params (1, 0xe0) */
	req[0] = 1; req[1] = 0xe0;
	req[3] = 5; req[4] = 8; req[7] = 1; req[8] = 2;
	send_cmd(qfd, app_id, req, 64, rsp, "SPI_PARAMS");

	/* 2. Chip ID (1, 0xd9) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd9;
	send_cmd(qfd, app_id, req, 64, rsp, "GET_CHIPID");
	printf("chip_id=0x%x\n", rsp[3]);

	/* 3. Transfer chip params (1, 0xdc), 320 bytes */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xdc;
	memcpy(&req[3], chip_params, sizeof(chip_params));
	send_cmd(qfd, app_id, req, 320, rsp, "CHIP_PARAMS");

	/* 4. Init dev (1, 0xd4) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd4;
	send_cmd(qfd, app_id, req, 64, rsp, "INIT_DEV");
	printf("after INIT_DEV: irq(126)=%d\n", get_irq(irq));

	/* 5. Read a few registers (1, 0xcf) */
	uint32_t regs[] = {0x00, 0x01, 0x10, 0x20, 0x31, 0x32, 0x36, 0x37};
	for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		char lbl[32];
		memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
		req[0] = 1; req[1] = 0xcf; req[4] = regs[i];
		snprintf(lbl, sizeof(lbl), "READ_REG 0x%02x", regs[i]);
		if (send_cmd(qfd, app_id, req, 64, rsp, lbl) == 0)
			printf("  reg[0x%02x] status=0x%x val=0x%x\n", regs[i], rsp[2], rsp[5]);
	}

	/* 6. Set capture mode (1, 0xca) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xca; req[3] = 0;
	send_cmd(qfd, app_id, req, 64, rsp, "SET_CAPTURE_MODE 0");

	/* 7. Adjust DACP (1, 0xd0) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd0; req[3] = 0;
	send_cmd(qfd, app_id, req, 64, rsp, "ADJUST_DACP");

	/* 8. Capture image (1, 0xd1) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd1;
	send_cmd(qfd, app_id, req, 64, rsp, "CAPTURE_IMG");

	/* 9. Set interrupt mode (1, 0xcb) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xcb; req[3] = 1; req[4] = 1;
	send_cmd(qfd, app_id, req, 64, rsp, "SET_INT_MODE 1");
	printf("after SET_INT_MODE 1: irq(126)=%d\n", get_irq(irq));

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

	close(qfd);
	close(irq); close(rst); close(pwr); close(gfd);
	return 0;
}
