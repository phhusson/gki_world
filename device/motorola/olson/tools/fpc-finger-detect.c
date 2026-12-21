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
struct qseecom_ioc_app_send_shm {
	__u32 app_id; __u32 shm_len; __u64 shm_ptr;
	__u32 req_len; __u32 rsp_len; __u64 rsp_ptr;
};
#define QSEECOM_IOC_APP_GET_ID   _IOWR('Q', 2, struct qseecom_ioc_app_id)
#define QSEECOM_IOC_APP_SEND_SHM _IOWR('Q', 5, struct qseecom_ioc_app_send_shm)

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int sensor_cmd(int fd, uint32_t app_id, uint32_t cmd, uint8_t *shm,
		      uint32_t shm_len, int32_t *out_status)
{
	uint8_t rsp[64] = {};
	uint32_t *h = (uint32_t *)shm;

	for (int retry = 0; retry < 10; retry++) {
		h[0] = 10;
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
		if (out_status)
			*out_status = st;
		if (rsp0 != 0) {
			fprintf(stderr, "sensor_cmd(%u): rsp0=%d st=%d\n", cmd, rsp0, st);
			return -1;
		}
		if (st != -12)
			return 0;
		usleep(10000);
	}
	return 0;
}

static int read_int_file(const char *path)
{
	char buf[32] = {};
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	return n > 0 ? atoi(buf) : -1;
}

static void hw_reset(void)
{
	int fd = open("/sys/devices/platform/fpc1020/hw_reset", O_WRONLY);
	if (fd >= 0) {
		if (write(fd, "1\n", 2) < 0) {}
		close(fd);
	}
}

int main(int argc, char **argv)
{
	int timeout_s = 15;
	int capture_now = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc)
			timeout_s = atoi(argv[++i]);
		else if (strcmp(argv[i], "--capture-now") == 0)
			capture_now = 1;
	}

	int qfd = open("/dev/qseecom", O_RDWR);
	if (qfd < 0) { perror("open /dev/qseecom"); return 1; }

	struct qseecom_ioc_app_id id = {};
	strncpy(id.name, "fpctzappfingerprint", sizeof(id.name) - 1);
	if (ioctl(qfd, QSEECOM_IOC_APP_GET_ID, &id) < 0) {
		perror("APP_GET_ID(fpctzappfingerprint)");
		return 1;
	}

	uint8_t shm[0x58];
	int32_t st = 0;

	hw_reset();
	memset(shm, 0, sizeof(shm));
	if (sensor_cmd(qfd, id.app_id, 0, shm, sizeof(shm), &st) < 0) return 1;
	printf("init: status=%d irq=%d cnt=%d\n",
	       st, read_int_file("/sys/devices/platform/fpc1020/irq"),
	       read_int_file("/sys/devices/platform/fpc1020/irq_cnt"));

	memset(shm, 0, sizeof(shm));
	if (sensor_cmd(qfd, id.app_id, 6, shm, sizeof(shm), &st) == 0) {
		uint16_t hwid = (uint16_t)(shm[0x0c] | (shm[0x0d] << 8));
		char lot[16] = {}, date[16] = {};
		memcpy(lot, shm + 0x0e, 7);
		memcpy(date, shm + 0x1a, 10);
		printf("OTP: hwid=0x%04x lot='%s' date='%s'\n", hwid, lot, date);
	}

	if (capture_now) {
		memset(shm, 0, sizeof(shm));
		shm[0x0c] = 0;
		sensor_cmd(qfd, id.app_id, 4, shm, sizeof(shm), &st);
		printf("capture_now: status=%d irq=%d cnt=%d\n",
		       st, read_int_file("/sys/devices/platform/fpc1020/irq"),
		       read_int_file("/sys/devices/platform/fpc1020/irq_cnt"));
	} else {
		memset(shm, 0, sizeof(shm));
		if (sensor_cmd(qfd, id.app_id, 3, shm, sizeof(shm), &st) < 0) return 1;

		int ifd = open("/sys/devices/platform/fpc1020/irq", O_RDONLY);
		char buf[16] = {};
		if (ifd >= 0) { if (read(ifd, buf, sizeof(buf) - 1) < 0) {} }

		int start_cnt = read_int_file("/sys/devices/platform/fpc1020/irq_cnt");
		int64_t deadline = now_ms() + (int64_t)timeout_s * 1000;
		printf("armed finger-down (cmd 3): status=%d irq=%d cnt=%d (waiting %ds...)\n",
		       st, atoi(buf), start_cnt, timeout_s);
		fflush(stdout);

		int detected = 0;
		while (now_ms() < deadline) {
			int rem = (int)(deadline - now_ms());
			if (rem <= 0) break;
			struct pollfd pfd = { .fd = ifd, .events = POLLPRI | POLLERR };
			int pr = poll(&pfd, 1, rem);
			if (pr < 0) { perror("poll"); break; }
			if (pr == 0) break;
			lseek(ifd, 0, SEEK_SET);
			memset(buf, 0, sizeof(buf));
			if (read(ifd, buf, sizeof(buf) - 1) < 0) {}
			int val = atoi(buf);
			int cnt = read_int_file("/sys/devices/platform/fpc1020/irq_cnt");
			if (val == 1 || cnt > start_cnt) {
				printf("FINGER IRQ! irq=%d cnt=%d (delta=%d)\n",
				       val, cnt, cnt - start_cnt);
				detected = 1;
				break;
			}
		}
		if (detected) {
			memset(shm, 0, sizeof(shm));
			shm[0x0c] = 1;
			sensor_cmd(qfd, id.app_id, 4, shm, sizeof(shm), &st);
			printf("capture: status=%d d[0..15]=", st);
			for (int i = 0x0c; i < 0x1c; i++) printf("%02x", shm[i]);
			printf("\n");
		} else {
			printf("timeout (%ds): no finger detected (irq=%d cnt=%d)\n",
			       timeout_s, read_int_file("/sys/devices/platform/fpc1020/irq"),
			       read_int_file("/sys/devices/platform/fpc1020/irq_cnt"));
		}
		if (ifd >= 0) close(ifd);
	}

	memset(shm, 0, sizeof(shm));
	sensor_cmd(qfd, id.app_id, 5, shm, sizeof(shm), &st);
	printf("sleep (cmd 5): status=%d\n", st);
	close(qfd);
	return 0;
}
