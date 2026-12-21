#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/types.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct qseecom_ioc_app_id { char name[64]; __u32 app_id; };
struct qseecom_ioc_app_send_shm {
	__u32 app_id; __u32 shm_len; __u64 shm_ptr;
	__u32 req_len; __u32 rsp_len; __u64 rsp_ptr;
};
#define QSEECOM_IOC_APP_GET_ID   _IOWR('Q', 2, struct qseecom_ioc_app_id)
#define QSEECOM_IOC_APP_SEND_SHM _IOWR('Q', 5, struct qseecom_ioc_app_send_shm)

static void run_cmd(int fd, uint32_t app_id, uint32_t g, uint32_t c, uint32_t arg8, uint32_t shm_len, const char *label)
{
	uint8_t *shm = calloc(1, shm_len);
	uint8_t rsp[64] = {};
	uint32_t *h = (uint32_t *)shm;
	h[0] = g; h[1] = c; h[2] = arg8;

	struct qseecom_ioc_app_send_shm s = {
		.app_id = app_id, .shm_len = shm_len,
		.shm_ptr = (uint64_t)(uintptr_t)shm,
		.req_len = 64, .rsp_len = sizeof(rsp),
		.rsp_ptr = (uint64_t)(uintptr_t)rsp,
	};
	int ret = ioctl(fd, QSEECOM_IOC_APP_SEND_SHM, &s);
	printf("%-22s (g=%u c=%u id=%u): ioctl=%d rsp0=%d res=%d err=%d extra=%d extra2=%d\n",
	       label, g, c, arg8, ret, *(int32_t *)rsp,
	       (int32_t)h[10], (int32_t)h[11], (int32_t)h[12], (int32_t)h[13]);
	printf("   d[0..27]: ");
	for (int i = 0x0c; i < 0x28; i++) printf("%02x", shm[i]);
	printf("\n");
	free(shm);
}

int main(void)
{
	int fd = open("/dev/qseecom", O_RDWR);
	if (fd < 0) { perror("open /dev/qseecom"); return 1; }
	struct qseecom_ioc_app_id id = {};
	strncpy(id.name, "fpctzappfingerprint", sizeof(id.name) - 1);
	if (ioctl(fd, QSEECOM_IOC_APP_GET_ID, &id) < 0) { perror("GET_ID"); return 1; }

	/* Factory sensor tests via group=5 cmd=4 */
	for (uint32_t t = 1; t <= 6; t++) {
		char lbl[32];
		snprintf(lbl, sizeof(lbl), "sensortest_%u", t);
		run_cmd(fd, id.app_id, 5, 4, t, 0x58, lbl);
	}
	close(fd);
	return 0;
}
