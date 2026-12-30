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

#include "qseecom_tee.h"

static void run_cmd(struct qsee_tee_session *sess, uint32_t g, uint32_t c,
		    uint32_t arg8, uint32_t shm_len, const char *label)
{
	uint8_t *shm = calloc(1, shm_len);
	uint8_t rsp[64] = {};
	uint32_t *h = (uint32_t *)shm;
	h[0] = g; h[1] = c; h[2] = arg8;

	int ret = qsee_tee_invoke_shm(sess, shm, shm_len, 64, rsp,
				      sizeof(rsp));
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
	struct qsee_tee_session sess;
	if (qsee_tee_open_by_name(NULL, "fpctzappfingerprint", &sess) < 0) {
		perror("TEE_IOC_OPEN_SESSION(fpctzappfingerprint)");
		return 1;
	}

	/* Factory sensor tests via group=5 cmd=4 */
	for (uint32_t t = 1; t <= 6; t++) {
		char lbl[32];
		snprintf(lbl, sizeof(lbl), "sensortest_%u", t);
		run_cmd(&sess, 5, 4, t, 0x58, lbl);
	}
	qsee_tee_close(&sess);
	return 0;
}
