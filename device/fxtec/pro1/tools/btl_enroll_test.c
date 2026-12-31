#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/types.h>
#include <poll.h>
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
	return ioctl(gfd, GPIO_V2_GET_LINE_IOCTL, &r) < 0 ? -1 : r.fd;
}

static int get_irq(int fd)
{
	struct gpio_v2_line_values v = {.mask = 1};
	return ioctl(fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &v) < 0 ? -1 : (int)v.bits;
}

static int qsend(struct qsee_tee_session *s, void *req, size_t rlen, void *rsp, size_t splen)
{
	return qsee_tee_invoke(s, req, (uint32_t)rlen, rsp, (uint32_t)splen);
}

static int init_sensor(struct qsee_tee_session *s)
{
	uint32_t req[80] = {0}, rsp[80] = {0};
	req[0] = 1; req[1] = 0xe0; req[3] = 5; req[4] = 8;
	if (qsend(s, req, 64, rsp, 64) < 0) return -1;
	usleep(50000);

	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd9;
	if (qsend(s, req, 64, rsp, 64) < 0) return -1;
	printf("chip_id=0x%x\n", rsp[3]);

	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xdc;
	memcpy(&req[3], fp_chip_params_3582p, sizeof(fp_chip_params_3582p));
	if (qsend(s, req, 320, rsp, 320) < 0) return -1;

	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd4;
	if (qsend(s, req, 64, rsp, 64) < 0) return -1;
	usleep(5000);

	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xdf; req[4] = 0;
	int ret = qsend(s, req, 64, rsp, 64);
	printf("SET_ACTIVE_GROUP(0): ret=%d st=%u\n", ret, rsp[2]);
	return ret;
}

static int list_fids(struct qsee_tee_session *s)
{
	uint32_t req[16] = {1, 0xcc, 0, 5}, rsp[16] = {0};
	int ret = qsend(s, req, 64, rsp, 64);
	printf("GET_FINGER_IDS: ret=%d st=%u count=%u", ret, rsp[2], rsp[4]);
	for (uint32_t i = 0; i < rsp[4] && i < 8; i++)
		printf(" fid[%u]=%u", i, rsp[5 + i]);
	printf("\n");
	return ret;
}

static int wait_irq(int fd, int timeout_ms)
{
	struct gpio_v2_line_event ev;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	/* If the line is already asserted, drain any stale event and return. */
	if (get_irq(fd) > 0) {
		while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN))
			if (read(fd, &ev, sizeof(ev)) <= 0)
				break;
		return 1;
	}

	if (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLIN)) {
		if (read(fd, &ev, sizeof(ev)) > 0)
			return 1;
	}
	return get_irq(fd) > 0;
}

static void drain_irq(int fd)
{
	struct gpio_v2_line_event ev;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN))
		if (read(fd, &ev, sizeof(ev)) <= 0)
			break;
}

static int capture_and_preprocess(struct qsee_tee_session *s, int irq,
				  uint32_t min_area, uint32_t min_qua,
				  uint32_t *out_area, uint32_t *out_qua,
				  uint32_t *out_dacp)
{
	uint32_t req[16] = {0}, rsp[16] = {0};
	uint32_t dacp = 0x7b;

	drain_irq(irq);
	req[0] = 1; req[1] = 0xca; req[3] = dacp;
	qsend(s, req, 64, rsp, 64);
	wait_irq(irq, 100);

	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd1; req[3] = 1; req[4] = dacp; req[6] = 1;
	if (qsend(s, req, 64, rsp, 64) < 0) return -1;
	uint32_t new_dacp = rsp[5] ? rsp[5] : dacp;

	drain_irq(irq);
	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xca; req[3] = new_dacp;
	qsend(s, req, 64, rsp, 64);
	wait_irq(irq, 100);

	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd1; req[3] = 0; req[4] = new_dacp; req[6] = 1;
	if (qsend(s, req, 64, rsp, 64) < 0) return -1;

	memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
	req[0] = 1; req[1] = 0xd2;
	uint8_t *ib = (uint8_t *)&req[3];
	ib[16] = (uint8_t)min_area;
	ib[18] = (uint8_t)min_qua;
	if (qsend(s, req, 64, rsp, 64) < 0) return -1;
	uint8_t *ob = (uint8_t *)&rsp[3];
	*out_area = ob[16];
	*out_qua = ob[18];
	*out_dacp = new_dacp;
	return (int)rsp[2];
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const char *app_name = argc > 1 ? argv[1] : "fingerprint";
	const char *cmd = argc > 2 ? argv[2] : "list";
	int max_steps = argc > 3 ? atoi(argv[3]) : 40;

	int gfd = open("/dev/gpiochip0", O_RDWR);
	int pwr = req_line(gfd, 25, GPIO_V2_LINE_FLAG_OUTPUT, 1, "btl_pwr");
	int rst = req_line(gfd, 7, GPIO_V2_LINE_FLAG_OUTPUT, 0, "btl_rst");
	int irq = req_line(gfd, 126, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_EDGE_RISING, 0, "btl_irq");
	if (pwr < 0 || rst < 0 || irq < 0) return 1;

	usleep(20000);
	struct gpio_v2_line_values hi = {.bits = 1, .mask = 1};
	ioctl(rst, GPIO_V2_LINE_SET_VALUES_IOCTL, &hi);
	usleep(50000);

	struct qsee_tee_session sess;
	if (qsee_tee_open_by_name(NULL, app_name, &sess) < 0) {
		fprintf(stderr, "open /dev/tee0 (%s): %s\n", app_name, strerror(errno));
		return 1;
	}
	printf("opened %s via /dev/tee0: session=%u app_id=%u\n",
	       app_name, sess.session, sess.app_id);

	if (init_sensor(&sess) < 0) goto out;
	list_fids(&sess);

	if (strcmp(cmd, "list") == 0) {
		goto out;
	} else if (strcmp(cmd, "enroll") == 0 || strcmp(cmd, "full") == 0) {
		uint32_t req[16] = {1, 0xc6, 0, 0, 0}, rsp[16] = {0};
		int ret = qsend(&sess, req, 64, rsp, 64);
		uint32_t fid = rsp[3];
		printf("BEGIN_ENROL: ret=%d st=%u fid=%u\n", ret, rsp[2], fid);
		if (ret < 0) goto out;

		uint32_t remaining = 14;
		int enrolled_ok = 0;
		for (int i = 0; i < max_steps && remaining > 0; i++) {
			uint32_t area = 0, qua = 0, dacp = 0;
			int pst = capture_and_preprocess(&sess, irq, 0x32, 0x1e, &area, &qua, &dacp);
			printf("  [%2d] cap pre_st=%d area=%u qua=%u dacp=0x%02x", i, pst, area, qua, dacp);
			if (pst == 0 && area >= 20) {
				memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
				req[0] = 1; req[1] = 0xc7; req[3] = remaining; req[4] = 0;
				ret = qsend(&sess, req, 64, rsp, 64);
				printf(" -> ENROL ret=%d st=%u rem=%u r4=%u r5=%u",
				       ret, rsp[2], rsp[3], rsp[4], rsp[5]);
				if (ret == 0 && (rsp[2] == 0 || (rsp[2] == 1 && rsp[3] < remaining))) {
					remaining = rsp[3];
					enrolled_ok++;
				}
			}
			printf("\n");
			usleep(350000);
		}

		if (enrolled_ok > 0 && remaining == 0) {
			memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
			req[0] = 1; req[1] = 0xc8; req[5] = fid; req[6] = 0;
			ret = qsend(&sess, req, 64, rsp, 64);
			printf("END_ENROL(fid=%u): ret=%d errno=%d st=%u r4=%u r5=%u\n",
			       fid, ret, ret ? errno : 0, rsp[2], rsp[4], rsp[5]);
			list_fids(&sess);
		} else {
			printf("skipping END_ENROL (ok=%d remaining=%u)\n", enrolled_ok, remaining);
		}

		if (strcmp(cmd, "full") == 0) {
			printf("--- STARTING IDENTIFY (20 steps) ---\n");
			sleep(1);
			for (int i = 0; i < 20; i++) {
				uint32_t area = 0, qua = 0, dacp = 0;
				int pst = capture_and_preprocess(&sess, irq, 0x32, 0x1e, &area, &qua, &dacp);
				printf("  [ID %2d] cap pre_st=%d area=%u qua=%u dacp=0x%02x", i, pst, area, qua, dacp);
				if (pst == 0 && area >= 20) {
					memset(req, 0, sizeof(req)); memset(rsp, 0, sizeof(rsp));
					req[0] = 1; req[1] = 0xd8; req[6] = 0; req[7] = 0;
					ret = qsend(&sess, req, 64, rsp, 64);
					printf(" -> IDENTIFY(0xd8) ret=%d st=%u fid=%u%s",
					       ret, rsp[4], rsp[5],
					       rsp[5] ? " MATCH!" : "");
				}
				printf("\n");
				usleep(350000);
			}
		}
	} else if (strcmp(cmd, "identify") == 0) {
		for (int i = 0; i < max_steps; i++) {
			uint32_t area = 0, qua = 0, dacp = 0;
			int pst = capture_and_preprocess(&sess, irq, 0x32, 0x1e, &area, &qua, &dacp);
			printf("  [%2d] cap pre_st=%d area=%u qua=%u dacp=0x%02x", i, pst, area, qua, dacp);
			if (pst == 0 && area >= 20) {
				uint32_t req[16] = {1, 0xd8, 0, 0, 0, 0, 0, 0}, rsp[16] = {0};
				int ret = qsend(&sess, req, 64, rsp, 64);
				printf(" -> IDENTIFY(0xd8) ret=%d st=%u fid=%u%s",
				       ret, rsp[4], rsp[5],
				       rsp[5] ? " MATCH!" : "");
			}
			printf("\n");
			usleep(350000);
		}
	}

out:
	qsee_tee_close(&sess);
	close(irq); close(rst); close(pwr); close(gfd);
	return 0;
}
