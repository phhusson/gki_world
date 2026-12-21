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

struct qseecom_ioc_app_id { char name[64]; __u32 app_id; };
struct qseecom_ioc_app_send {
	__u32 app_id; __u32 req_len; __u32 rsp_len; __u32 _pad;
	__u64 req_ptr; __u64 rsp_ptr;
};
struct qseecom_ioc_app_send_shm {
	__u32 app_id; __u32 shm_len; __u64 shm_ptr;
	__u32 req_len; __u32 rsp_len; __u64 rsp_ptr;
};
#define QSEECOM_IOC_APP_GET_ID   _IOWR('Q', 2, struct qseecom_ioc_app_id)
#define QSEECOM_IOC_APP_SEND     _IOWR('Q', 4, struct qseecom_ioc_app_send)
#define QSEECOM_IOC_APP_SEND_SHM _IOWR('Q', 5, struct qseecom_ioc_app_send_shm)

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int ta_cmd(int fd, uint32_t app_id, uint32_t grp, uint32_t cmd,
		  uint8_t *shm, uint32_t shm_len, int32_t *out_st)
{
	uint8_t rsp[64] = {};
	uint32_t *h = (uint32_t *)shm;
	for (int r = 0; r < 10; r++) {
		h[0] = grp;
		h[1] = cmd;
		struct qseecom_ioc_app_send_shm s = {
			.app_id = app_id, .shm_len = shm_len,
			.shm_ptr = (uint64_t)(uintptr_t)shm,
			.req_len = 64, .rsp_len = sizeof(rsp),
			.rsp_ptr = (uint64_t)(uintptr_t)rsp,
		};
		if (ioctl(fd, QSEECOM_IOC_APP_SEND_SHM, &s) < 0) {
			perror("QSEECOM_IOC_APP_SEND_SHM");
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

static int capture_once(int qfd, uint32_t app_id, int timeout_s)
{
	uint8_t shm[0x58];
	int32_t st = 0;
	memset(shm, 0, sizeof(shm));
	if (ta_cmd(qfd, app_id, 10, 3, shm, sizeof(shm), &st) < 0) return -1;
	if (!wait_irq(timeout_s * 1000)) return -2;
	memset(shm, 0, sizeof(shm));
	shm[0x0c] = 1;
	if (ta_cmd(qfd, app_id, 10, 4, shm, sizeof(shm), &st) < 0) return -1;
	return st;
}

static void wait_lift(int qfd, uint32_t app_id)
{
	uint8_t shm[0x58];
	int32_t st = 0;
	memset(shm, 0, sizeof(shm));
	ta_cmd(qfd, app_id, 10, 2, shm, sizeof(shm), &st);
	wait_irq(5000);
	usleep(150000);
}


static int authorize_enroll(int fd, uint32_t fpc_id)
{
	struct qseecom_ioc_app_id km = {};
	strncpy(km.name, "keymaster64", sizeof(km.name) - 1);
	if (ioctl(fd, QSEECOM_IOC_APP_GET_ID, &km) < 0) return -1;

	const char pw[] = "1234";
	uint8_t enr_req[36] = {};
	((uint32_t *)enr_req)[0] = 0x1001;
	((uint32_t *)enr_req)[6] = 32;
	((uint32_t *)enr_req)[7] = 4;
	memcpy(enr_req + 32, pw, 4);
	uint8_t enr_rsp[1024] = {};
	struct qseecom_ioc_app_send s1 = { km.app_id, sizeof(enr_req), sizeof(enr_rsp), 0, (uint64_t)(uintptr_t)enr_req, (uint64_t)(uintptr_t)enr_rsp };
	if (ioctl(fd, QSEECOM_IOC_APP_SEND, &s1) < 0 || *(int32_t *)enr_rsp != 0) {
		printf("gk.enroll failed: st=%d\n", *(int32_t *)enr_rsp);
		return -1;
	}
	uint32_t h_off = ((uint32_t *)enr_rsp)[1], h_len = ((uint32_t *)enr_rsp)[2];

	uint8_t fshm[0x60] = {};
	int32_t fst = 0;
	ta_cmd(fd, fpc_id, 3, 2, fshm, sizeof(fshm), &fst);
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
	struct qseecom_ioc_app_send s2 = { km.app_id, vlen, sizeof(vrsp), 0, (uint64_t)(uintptr_t)vreq, (uint64_t)(uintptr_t)vrsp };
	if (ioctl(fd, QSEECOM_IOC_APP_SEND, &s2) < 0 || *(int32_t *)vrsp != 0) {
		printf("gk.verify failed: st=%d\n", *(int32_t *)vrsp);
		free(vreq);
		return -1;
	}
	free(vreq);
	uint32_t hat_off = ((uint32_t *)vrsp)[1], hat_len = ((uint32_t *)vrsp)[2];

	memset(fshm, 0, sizeof(fshm));
	((uint32_t *)fshm)[3] = hat_len;
	memcpy(fshm + 16, vrsp + hat_off, hat_len);
	ta_cmd(fd, fpc_id, 3, 3, fshm, sizeof(fshm), &fst);
	printf("authorize_enroll: hat_len=%u verify_hat st=%d\n", hat_len, fst);
	return fst;
}

int main(int argc, char **argv)
{
	int timeout_s = 25;
	if (argc >= 2) timeout_s = atoi(argv[1]);

	int qfd = open("/dev/qseecom", O_RDWR);
	if (qfd < 0) { perror("open /dev/qseecom"); return 1; }
	struct qseecom_ioc_app_id id = {};
	strncpy(id.name, "fpctzappfingerprint", sizeof(id.name) - 1);
	if (ioctl(qfd, QSEECOM_IOC_APP_GET_ID, &id) < 0) { perror("GET_ID"); return 1; }

	int rfd = open("/sys/devices/platform/fpc1020/hw_reset", O_WRONLY);
	if (rfd >= 0) { if (write(rfd, "1\n", 2) < 0) {} close(rfd); }

	uint8_t shm[0x58];
	int32_t st = 0;
	memset(shm, 0, sizeof(shm));
	if (ta_cmd(qfd, id.app_id, 10, 0, shm, sizeof(shm), &st) < 0) return 1;

	memset(shm, 0, sizeof(shm));
	((uint32_t *)shm)[3] = 0;
	ta_cmd(qfd, id.app_id, 11, 9, shm, sizeof(shm), &st);
	printf("set_active_group(0): st=%d\n", st);

	memset(shm, 0, sizeof(shm));
	ta_cmd(qfd, id.app_id, 11, 6, shm, sizeof(shm), &st);
	printf("load_empty_db (11,6): st=%d\n", st);
	authorize_enroll(qfd, id.app_id);

	memset(shm, 0, sizeof(shm));
	ta_cmd(qfd, id.app_id, 11, 0, shm, sizeof(shm), &st);
	printf("begin_enroll: st=%d\n", st);
	if (st != 0) goto out;

	uint32_t rem = 99;
	for (int step = 1; step <= 25 && rem > 0; step++) {
		printf("[%d] tap finger on sensor...\n", step);
		fflush(stdout);
		int cst = capture_once(qfd, id.app_id, timeout_s);
		if (cst == -2) { printf("  timeout waiting for finger\n"); goto out; }
		if (cst != 0) {
			printf("  capture st=%d (retry)\n", cst);
			usleep(200000);
			continue;
		}
		memset(shm, 0, sizeof(shm));
		ta_cmd(qfd, id.app_id, 11, 1, shm, sizeof(shm), &st);
		rem = ((uint32_t *)shm)[3];
		printf("  enroll: st=%d remaining=%u\n", st, rem);
		fflush(stdout);
		if (rem > 0) {
			printf("  lift finger...\n");
			fflush(stdout);
			wait_lift(qfd, id.app_id);
		}
	}

	if (rem == 0) {
		memset(shm, 0, sizeof(shm));
		ta_cmd(qfd, id.app_id, 11, 2, shm, sizeof(shm), &st);
		uint32_t fid = ((uint32_t *)shm)[3];
		printf("ENROLLED! end_enroll: st=%d fid=%u\n", st, fid);

		memset(shm, 0, sizeof(shm));
		((uint32_t *)shm)[3] = 5;
		ta_cmd(qfd, id.app_id, 11, 7, shm, sizeof(shm), &st);
		uint32_t cnt = ((uint32_t *)shm)[3];
		printf("get_ids: st=%d count=%u", st, cnt);
		for (uint32_t i = 0; i < cnt && i < 5; i++)
			printf(" fid[%u]=%u", i, ((uint32_t *)shm)[4 + i]);
		printf("\n");

		printf("lift finger for identify test...\n");
		fflush(stdout);
		wait_lift(qfd, id.app_id);
		printf("tap finger to IDENTIFY...\n");
		fflush(stdout);
		int cst = capture_once(qfd, id.app_id, timeout_s);
		if (cst == 0) {
			memset(shm, 0, sizeof(shm));
			ta_cmd(qfd, id.app_id, 11, 3, shm, sizeof(shm), &st);
			uint32_t *w = (uint32_t *)shm;
			printf("IDENTIFY: st=%d fid=%u info=[%u, %u, %u, %u, %u]\n",
			       st, w[3], w[4], w[5], w[6], w[7], w[8]);
		} else {
			printf("identify capture st=%d\n", cst);
		}
	}

out:
	memset(shm, 0, sizeof(shm));
	ta_cmd(qfd, id.app_id, 10, 5, shm, sizeof(shm), &st);
	close(qfd);
	return 0;
}
