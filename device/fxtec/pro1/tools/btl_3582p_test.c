#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/types.h>
#include <math.h>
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

/* Exact 300-byte fingerprint_chip_parmas_t for BF3582P (0x5783, r3d != 0) */
static const uint32_t fp_chip_params_3582p[75] = {
	/* 0x000: reg_values_3582P (21 pairs = 42 bytes) */
	0x40130034, 0x382b0013, 0x00115810, 0x00230612, 0x00254524, 0x7b1b0526, 0x901d7b1c, 0x2e31901e,
	0x01173332, 0xb339e12d, 0x0000713d, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	/* 0x060: pad, {fd=1,cap=8,intdacp=0x7b,capdacp=0x7b}, {r31=0x2e,r32=0x33,intUp=0x5c,intDown=0x58},
	 *        alg=34, tpl_kb=400, W=60, H=80, reg_cnt=21 */
	0x00000000, 0x7b7b0801, 0x585c332e, 0x00000022, 0x00000190, 0x0000003c, 0x00000050, 0x00000015,
	/* 0x080: debug=1, chip_id=0x5783, enroll/auth/switch params */
	0x00000001, 0x00005783, 0x0000000e, 0x0000000e, 0x0000000e, 0x00000001, 0x00000001, 0x00000001,
	/* 0x0a0: switch/enroll params, "v2.2\0" @ 0xac */
	0x00000000, 0x00000005, 0x00000008, 0x322e3276, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	/* 0x0e0: "BF3582P\0" @ 0xec */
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

static int get_irq(int fd)
{
	struct gpio_v2_line_values v = {.mask = 1};
	if (ioctl(fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &v) < 0) return -1;
	return (int)v.bits;
}

static int qsend(int qfd, __u32 app_id, void *req, size_t rlen, void *rsp, size_t splen)
{
	struct qseecom_ioc_app_send s = {
		.app_id = app_id, .req_len = rlen, .rsp_len = splen,
		.req_ptr = (uintptr_t)req, .rsp_ptr = (uintptr_t)rsp,
	};
	return ioctl(qfd, QSEECOM_IOC_APP_SEND, &s);
}

static int rreg(int qfd, __u32 app_id, uint32_t reg)
{
	uint32_t req[16] = {1, 0xcf, 0, 0, reg}, rsp[16] = {0};
	return qsend(qfd, app_id, req, 64, rsp, 64) == 0 ? (int)rsp[5] : -1;
}

static void dump_regs(int qfd, __u32 app_id, int irq, const char *lbl)
{
	printf("=== %s (irq=%d r34=0x%02x) ===\n", lbl, get_irq(irq), rreg(qfd, app_id, 0x34));
	for (uint32_t r = 0; r < 0x40; r++) {
		if ((r & 0x0f) == 0) printf("  %02x:", r);
		printf(" %02x", rreg(qfd, app_id, r) & 0xff);
		if ((r & 0x0f) == 0x0f) printf("\n");
	}
}

static void dump_img_stats(const uint8_t *img, int n)
{
	uint8_t mn = 255, mx = 0;
	double sum = 0, sum2 = 0;
	int nz = 0;
	for (int i = 0; i < n; i++) {
		uint8_t p = img[i];
		if (p < mn) mn = p;
		if (p > mx) mx = p;
		if (p) nz++;
		sum += p;
		sum2 += (double)p * (double)p;
	}
	double mean = sum / n;
	double var = sum2 / n - mean * mean;
	if (var < 0) var = 0;
	printf("IMG(60x80=%d): min=%u max=%u mean=%.2f std=%.2f nz=%d/%d first16:",
	       n, mn, mx, mean, sqrt(var), nz, n);
	for (int i = 0; i < 16; i++) printf(" %02x", img[i]);
	printf("\n");
}

int main(int argc, char **argv)
{
	__u32 app_id = argc > 1 ? (__u32)strtoul(argv[1], NULL, 0) : 131074;
	int poll_irq = (argc > 2 && strcmp(argv[2], "--irq") == 0);
	int gfd = open("/dev/gpiochip0", O_RDWR);
	int pwr = req_line(gfd, 25, GPIO_V2_LINE_FLAG_OUTPUT, 1, "btl_pwr");
	int rst = req_line(gfd, 7, GPIO_V2_LINE_FLAG_OUTPUT, 0, "btl_rst");
	int irq = req_line(gfd, 126, GPIO_V2_LINE_FLAG_INPUT, 0, "btl_irq");
	if (pwr < 0 || rst < 0 || irq < 0) return 1;

	usleep(20000);
	struct gpio_v2_line_values hi = {.bits = 1, .mask = 1};
	ioctl(rst, GPIO_V2_LINE_SET_VALUES_IOCTL, &hi);
	usleep(50000);

	int qfd = open("/dev/qseecom", O_RDWR);
	if (qfd < 0) { perror("open /dev/qseecom"); return 1; }

	uint32_t req[80] = {0}, rsp[80] = {0};

	/* 1. SPI_PARAMS (0xe0) */
	req[0] = 1; req[1] = 0xe0; req[3] = 5; req[4] = 8;
	printf("SPI_PARAMS: ret=%d st=%u\n", qsend(qfd, app_id, req, 64, rsp, 64), rsp[2]);
	usleep(50000);

	/* 2. GET_CHIPID (0xd9) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd9;
	printf("GET_CHIPID: ret=%d st=%u id=0x%x\n", qsend(qfd, app_id, req, 64, rsp, 64), rsp[2], rsp[3]);

	/* 3. Read r3d (BF3582P vs BF3690) */
	printf("READ_REG(0x3d)=0x%02x (%s)\n", rreg(qfd, app_id, 0x3d),
	       rreg(qfd, app_id, 0x3d) ? "BF3582P" : "BF3690");

	/* 4. CHIP_PARAMS (0xdc) with exact 300-byte fingerprint_chip_parmas_t */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xdc;
	memcpy(&req[3], fp_chip_params_3582p, sizeof(fp_chip_params_3582p));
	printf("CHIP_PARAMS(3582P): ret=%d st=%u\n", qsend(qfd, app_id, req, 320, rsp, 320), rsp[2]);

	/* 5. INIT_DEV (0xd4) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd4;
	printf("INIT_DEV: ret=%d st=%u\n", qsend(qfd, app_id, req, 64, rsp, 64), rsp[2]);
	usleep(5000);

	dump_regs(qfd, app_id, irq, "AFTER_INIT_3582P");

	/* 6. SET_INT_MODE(0x7b, 1) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xcb; req[3] = 0x7b; req[4] = 1;
	printf("SET_INT_MODE(0x7b,1): ret=%d st=%u r34=0x%02x r1c=0x%02x irq=%d\n",
	       qsend(qfd, app_id, req, 64, rsp, 64), rsp[2],
	       rreg(qfd, app_id, 0x34), rreg(qfd, app_id, 0x1c), get_irq(irq));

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

	/* 7. Pass 1: SET_CAPTURE_MODE(0x7b) -> wait irq -> CAPTURE_IMG(auto=1, dacp=0x7b, 0, 1) */
	uint32_t dacp = 0x7b;
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xca; req[3] = dacp;
	qsend(qfd, app_id, req, 64, rsp, 64);
	int w;
	for (w = 0; w < 20 && get_irq(irq) == 0; w++) usleep(5000);
	printf("PASS1 wait=%dms irq=%d r34=0x%02x\n", w * 5, get_irq(irq), rreg(qfd, app_id, 0x34));

	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd1; req[3] = 1; req[4] = dacp; req[5] = 0; req[6] = 1;
	int cret1 = qsend(qfd, app_id, req, 64, rsp, 64);
	uint32_t new_dacp = rsp[5] ? rsp[5] : dacp;
	printf("PASS1 CAPTURE_IMG: ret=%d st=%u new_dacp=0x%02x\n", cret1, rsp[2], new_dacp);

	/* 8. Pass 2: SET_CAPTURE_MODE(new_dacp) -> wait irq -> CAPTURE_IMG(auto=0, dacp=new_dacp, 0, 1) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xca; req[3] = new_dacp;
	qsend(qfd, app_id, req, 64, rsp, 64);
	for (w = 0; w < 20 && get_irq(irq) == 0; w++) usleep(5000);
	printf("PASS2 wait=%dms irq=%d r34=0x%02x\n", w * 5, get_irq(irq), rreg(qfd, app_id, 0x34));

	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd1; req[3] = 0; req[4] = new_dacp; req[5] = 0; req[6] = 1;
	int cret2 = qsend(qfd, app_id, req, 64, rsp, 64);
	printf("PASS2 CAPTURE_IMG: ret=%d st=%u r5=0x%02x\n", cret2, rsp[2], rsp[5]);

	/* 9. DEBUG_CMD (0xd3) to dump raw 60x80 image */
	uint8_t *dreq = calloc(1, 0x6440);
	uint8_t *drsp = calloc(1, 0x8000);
	if (dreq && drsp) {
		((uint32_t *)dreq)[0] = 1;
		((uint32_t *)dreq)[1] = 0xd3;
		int dret = qsend(qfd, app_id, dreq, 0x6440, drsp, 0x8000);
		printf("DEBUG_CMD(0xd3): ret=%d st=%u\n", dret, ((uint32_t *)drsp)[2]);
		if (dret == 0)
			dump_img_stats(drsp + 0x14, 60 * 80);
	}
	free(dreq); free(drsp);

	/* 10. IMG_PREPROCESS (0xd2) with min_area=0x0a, min_qua=0x1e */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd2;
	uint8_t *ib = (uint8_t *)&req[3];
	ib[16] = 0x0a; ib[18] = 0x1e;
	int pret = qsend(qfd, app_id, req, 64, rsp, 64);
	uint8_t *ob = (uint8_t *)&rsp[3];
	printf("IMG_PREPROCESS: ret=%d st=%u area=%u qua=%u\n", pret, rsp[2], ob[16], ob[18]);

	/* 11. ADJUST_DACP (0xd0) */
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd0; req[3] = new_dacp;
	int aret = qsend(qfd, app_id, req, 64, rsp, 64);
	printf("ADJUST_DACP(0x%02x): ret=%d st=%u -> 0x%02x\n", new_dacp, aret, rsp[2], rsp[3]);

	close(qfd); close(irq); close(rst); close(pwr); close(gfd);
	return 0;
}
