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
	int gfd = open("/dev/gpiochip0", O_RDWR);
	if (gfd < 0) { perror("open gpiochip0"); return 1; }

	int pwr = req_line(gfd, 25, GPIO_V2_LINE_FLAG_OUTPUT, 1, "btl_pwr");
	int rst = req_line(gfd, 7, GPIO_V2_LINE_FLAG_OUTPUT, 0, "btl_rst");
	int irq = req_line(gfd, 126, GPIO_V2_LINE_FLAG_INPUT, 0, "btl_irq");
	if (pwr < 0 || rst < 0 || irq < 0) return 1;

	usleep(20000);
	struct gpio_v2_line_values v = {.bits = 1, .mask = 1};
	if (ioctl(rst, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) < 0) perror("set rst=1");
	usleep(50000);

	struct gpio_v2_line_values iv = {.mask = 1};
	ioctl(irq, GPIO_V2_LINE_GET_VALUES_IOCTL, &iv);
	printf("GPIO pwr(25)=1 rst(7)=1 irq(126)=%llu\n", (unsigned long long)iv.bits);

	int qfd = open("/dev/qseecom", O_RDWR);
	if (qfd < 0) { perror("open /dev/qseecom"); return 1; }

	uint32_t req[16] = {0}, rsp[16] = {0};
	req[0] = 1; req[1] = 0xd9;
	send_cmd(qfd, app_id, req, sizeof(req), rsp, "GET_CHIPID_1");
	printf("chip_id=0x%x\n", rsp[3]);

	if (argc > 2 && strcmp(argv[2], "spi") == 0) {
		memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
		req[0] = 1; req[1] = 0xe0;
		req[3] = 5; req[4] = 8; req[7] = 1; req[8] = 2;
		send_cmd(qfd, app_id, req, sizeof(req), rsp, "SPI_PARAMS");
		memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
		req[0] = 1; req[1] = 0xd9;
		send_cmd(qfd, app_id, req, sizeof(req), rsp, "GET_CHIPID_2");
		printf("chip_id_2=0x%x\n", rsp[3]);
	}

	close(qfd);
	close(irq); close(rst); close(pwr); close(gfd);
	return 0;
}
