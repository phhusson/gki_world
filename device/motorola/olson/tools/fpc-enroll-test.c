#include <errno.h>
#include <fcntl.h>
#include <linux/types.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "qseecom_tee.h"

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int ta_cmd(struct qsee_tee_session *sess, uint32_t grp, uint32_t cmd,
		  uint8_t *shm, uint32_t shm_len, int32_t *out_st)
{
	uint8_t rsp[64] = {};
	uint32_t *h = (uint32_t *)shm;
	for (int r = 0; r < 10; r++) {
		h[0] = grp;
		h[1] = cmd;
		if (qsee_tee_invoke_shm(sess, shm, shm_len, 64, rsp,
					sizeof(rsp)) < 0) {
			perror("TEE_IOC_INVOKE SHM");
			return -1;
		}
		int32_t rsp0 = *(int32_t *)rsp;
		int32_t st = (int32_t)h[2];
		if (out_st) *out_st = st;
		if (rsp0 != 0) {
			fprintf(stderr, "ta(%u,%u): rsp0=%d st=%d\n", grp, cmd, rsp0, st);
			return -1;
		}
		if (grp == 10 && st == -12) {
			usleep(10000);
			continue;
		}
		return 0;
	}
	return 0;
}

static int read_int(const char *path)
{
	char b[32] = {};
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 ? atoi(b) : -1;
}

static int wait_irq(int timeout_ms)
{
	int ifd = open("/sys/devices/platform/fpc1020/irq", O_RDONLY);
	if (ifd < 0) return -1;
	char b[16] = {};
	if (read(ifd, b, sizeof(b) - 1) < 0) {}
	int start_cnt = read_int("/sys/devices/platform/fpc1020/irq_cnt");
	int64_t end = now_ms() + timeout_ms;
	int hit = 0;
	while (now_ms() < end) {
		int rem = (int)(end - now_ms());
		if (rem <= 0) break;
		struct pollfd p = { .fd = ifd, .events = POLLPRI | POLLERR };
		int pr = poll(&p, 1, rem);
		if (pr <= 0) break;
		lseek(ifd, 0, SEEK_SET);
		memset(b, 0, sizeof(b));
		if (read(ifd, b, sizeof(b) - 1) < 0) {}
		if (atoi(b) == 1 || read_int("/sys/devices/platform/fpc1020/irq_cnt") > start_cnt) {
			hit = 1;
			break;
		}
	}
	close(ifd);
	return hit;
}

static int capture_once(struct qsee_tee_session *sess, int timeout_s)
{
	uint8_t shm[0x58];
	int32_t st = 0;
	memset(shm, 0, sizeof(shm));
	if (ta_cmd(sess, 10, 3, shm, sizeof(shm), &st) < 0) return -1;
	if (!wait_irq(timeout_s * 1000)) return -2;
	memset(shm, 0, sizeof(shm));
	shm[0x0c] = 1;
	if (ta_cmd(sess, 10, 4, shm, sizeof(shm), &st) < 0) return -1;
	return st;
}

static void wait_lift(struct qsee_tee_session *sess)
{
	uint8_t shm[0x58];
	int32_t st = 0;
	memset(shm, 0, sizeof(shm));
	ta_cmd(sess, 10, 2, shm, sizeof(shm), &st);
	wait_irq(5000);
	usleep(150000);
}


static int authorize_enroll(struct qsee_tee_session *fpc)
{
	struct qsee_tee_session km;
	if (qsee_tee_open_by_name(NULL, "keymaster64", &km) < 0) {
		perror("TEE_IOC_OPEN_SESSION(keymaster64)");
		return -1;
	}

	const char pw[] = "1234";
	uint8_t enr_req[36] = {};
	((uint32_t *)enr_req)[0] = 0x1001;
	((uint32_t *)enr_req)[6] = 32;
	((uint32_t *)enr_req)[7] = 4;
	memcpy(enr_req + 32, pw, 4);
	uint8_t enr_rsp[1024] = {};
	if (qsee_tee_invoke(&km, enr_req, sizeof(enr_req), enr_rsp,
			    sizeof(enr_rsp)) < 0 || *(int32_t *)enr_rsp != 0) {
		printf("gk.enroll failed: st=%d\n", *(int32_t *)enr_rsp);
		qsee_tee_close(&km);
		return -1;
	}
	uint32_t h_off = ((uint32_t *)enr_rsp)[1], h_len = ((uint32_t *)enr_rsp)[2];

	uint8_t fshm[0x60] = {};
	int32_t fst = 0;
	ta_cmd(fpc, 3, 2, fshm, sizeof(fshm), &fst);
	uint64_t challenge;
	memcpy(&challenge, fshm + 8, 8);

	uint32_t vlen = 32 + h_len + 4;
	uint8_t *vreq = calloc(1, vlen);
	((uint32_t *)vreq)[0] = 0x1002;
	memcpy(vreq + 8, &challenge, 8);
	((uint32_t *)vreq)[4] = 32;
	((uint32_t *)vreq)[5] = h_len;
	((uint32_t *)vreq)[6] = 32 + h_len;
	((uint32_t *)vreq)[7] = 4;
	memcpy(vreq + 32, enr_rsp + h_off, h_len);
	memcpy(vreq + 32 + h_len, pw, 4);
	uint8_t vrsp[1024] = {};
	if (qsee_tee_invoke(&km, vreq, vlen, vrsp, sizeof(vrsp)) < 0 ||
	    *(int32_t *)vrsp != 0) {
		printf("gk.verify failed: st=%d\n", *(int32_t *)vrsp);
		free(vreq);
		qsee_tee_close(&km);
		return -1;
	}
	free(vreq);
	qsee_tee_close(&km);
	uint32_t hat_off = ((uint32_t *)vrsp)[1], hat_len = ((uint32_t *)vrsp)[2];

	memset(fshm, 0, sizeof(fshm));
	((uint32_t *)fshm)[3] = hat_len;
	memcpy(fshm + 16, vrsp + hat_off, hat_len);
	ta_cmd(fpc, 3, 3, fshm, sizeof(fshm), &fst);
	printf("authorize_enroll: hat_len=%u verify_hat st=%d\n", hat_len, fst);
	return fst;
}

int main(int argc, char **argv)
{
	int timeout_s = 25;
	if (argc >= 2) timeout_s = atoi(argv[1]);

	struct qsee_tee_session fpc;
	if (qsee_tee_open_by_name(NULL, "fpctzappfingerprint", &fpc) < 0) {
		perror("TEE_IOC_OPEN_SESSION(fpctzappfingerprint)");
		return 1;
	}

	int rfd = open("/sys/devices/platform/fpc1020/hw_reset", O_WRONLY);
	if (rfd >= 0) { if (write(rfd, "1\n", 2) < 0) {} close(rfd); }

	uint8_t shm[0x58];
	int32_t st = 0;
	memset(shm, 0, sizeof(shm));
	if (ta_cmd(&fpc, 10, 0, shm, sizeof(shm), &st) < 0) return 1;

	memset(shm, 0, sizeof(shm));
	((uint32_t *)shm)[3] = 0;
	ta_cmd(&fpc, 11, 9, shm, sizeof(shm), &st);
	printf("set_active_group(0): st=%d\n", st);

	memset(shm, 0, sizeof(shm));
	ta_cmd(&fpc, 11, 6, shm, sizeof(shm), &st);
	printf("load_empty_db (11,6): st=%d\n", st);
	authorize_enroll(&fpc);

	memset(shm, 0, sizeof(shm));
	ta_cmd(&fpc, 11, 0, shm, sizeof(shm), &st);
	printf("begin_enroll: st=%d\n", st);
	if (st != 0) goto out;

	uint32_t rem = 99;
	for (int step = 1; step <= 25 && rem > 0; step++) {
		printf("[%d] tap finger on sensor...\n", step);
		fflush(stdout);
		int cst = capture_once(&fpc, timeout_s);
		if (cst == -2) { printf("  timeout waiting for finger\n"); goto out; }
		if (cst != 0) {
			printf("  capture st=%d (retry)\n", cst);
			usleep(200000);
			continue;
		}
		memset(shm, 0, sizeof(shm));
		ta_cmd(&fpc, 11, 1, shm, sizeof(shm), &st);
		rem = ((uint32_t *)shm)[3];
		printf("  enroll: st=%d remaining=%u\n", st, rem);
		fflush(stdout);
		if (rem > 0) {
			printf("  lift finger...\n");
			fflush(stdout);
			wait_lift(&fpc);
		}
	}

	if (rem == 0) {
		memset(shm, 0, sizeof(shm));
		ta_cmd(&fpc, 11, 2, shm, sizeof(shm), &st);
		uint32_t fid = ((uint32_t *)shm)[3];
		printf("ENROLLED! end_enroll: st=%d fid=%u\n", st, fid);

		memset(shm, 0, sizeof(shm));
		((uint32_t *)shm)[3] = 5;
		ta_cmd(&fpc, 11, 7, shm, sizeof(shm), &st);
		uint32_t cnt = ((uint32_t *)shm)[3];
		printf("get_ids: st=%d count=%u", st, cnt);
		for (uint32_t i = 0; i < cnt && i < 5; i++)
			printf(" fid[%u]=%u", i, ((uint32_t *)shm)[4 + i]);
		printf("\n");

		printf("lift finger for identify test...\n");
		fflush(stdout);
		wait_lift(&fpc);
		printf("tap finger to IDENTIFY...\n");
		fflush(stdout);
		int cst = capture_once(&fpc, timeout_s);
		if (cst == 0) {
			memset(shm, 0, sizeof(shm));
			ta_cmd(&fpc, 11, 3, shm, sizeof(shm), &st);
			uint32_t *w = (uint32_t *)shm;
			printf("IDENTIFY: st=%d fid=%u info=[%u, %u, %u, %u, %u]\n",
			       st, w[3], w[4], w[5], w[6], w[7], w[8]);
		} else {
			printf("identify capture st=%d\n", cst);
		}
	}

out:
	memset(shm, 0, sizeof(shm));
	ta_cmd(&fpc, 10, 5, shm, sizeof(shm), &st);
	qsee_tee_close(&fpc);
	return 0;
}
