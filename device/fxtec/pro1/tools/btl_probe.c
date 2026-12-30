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

static int send_cmd(struct qsee_tee_session *s, uint32_t *req, size_t rlen,
		    uint32_t *rsp, const char *lbl)
{
	int ret = qsee_tee_invoke(s, req, rlen, rsp, rlen);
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

	struct qsee_tee_session sess;
	if (qsee_tee_open_by_name(NULL, app_name, &sess) < 0) {
		fprintf(stderr, "open /dev/tee0 (%s): %s\n", app_name, strerror(errno));
		return 1;
	}
	printf("opened %s via /dev/tee0: session=%u app_id=%u\n",
	       app_name, sess.session, sess.app_id);

	uint32_t req[16] = {0}, rsp[16] = {0};
	req[0] = 1; req[1] = 0xd9;
	send_cmd(&sess, req, sizeof(req), rsp, "GET_CHIPID_1");
	printf("chip_id=0x%x\n", rsp[3]);

	if (argc > 2 && strcmp(argv[2], "spi") == 0) {
		memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
		req[0] = 1; req[1] = 0xe0;
		req[3] = 5; req[4] = 8;
		send_cmd(&sess, req, sizeof(req), rsp, "SPI_PARAMS");
		memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
		req[0] = 1; req[1] = 0xd9;
		send_cmd(&sess, req, sizeof(req), rsp, "GET_CHIPID_2");
		printf("chip_id_2=0x%x\n", rsp[3]);
	}

	qsee_tee_close(&sess);
	close(irq); close(rst); close(pwr); close(gfd);
	return 0;
}
