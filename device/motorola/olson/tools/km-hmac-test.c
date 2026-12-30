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

static int km_send(struct qsee_tee_session *km, const void *req,
		   uint32_t req_len, void *rsp, uint32_t rsp_len)
{
	return qsee_tee_invoke(km, req, req_len, rsp, rsp_len);
}

int main(void)
{
	struct qsee_tee_session km;
	if (qsee_tee_open_by_name(NULL, "keymaster64", &km) < 0) {
		perror("TEE_IOC_OPEN_SESSION(keymaster64)");
		return 1;
	}
	printf("keymaster64 app_id=%u\n", km.app_id);

	/* 1. get_hmac_sharing_parameters (0x20e) */
	uint32_t get_req[1] = { 0x20e };
	uint8_t get_rsp[256] = {};
	int ret = km_send(&km, get_req, sizeof(get_req), get_rsp, sizeof(get_rsp));
	int32_t st = *(int32_t *)get_rsp;
	printf("get_hmac_sharing_parameters (0x20e): ioctl=%d status=%d\n", ret, st);
	if (ret != 0 || st != 0) {
		/* Try 0x706 (TA minor version 2) */
		get_req[0] = 0x706;
		memset(get_rsp, 0, sizeof(get_rsp));
		ret = km_send(&km, get_req, sizeof(get_req), get_rsp, sizeof(get_rsp));
		st = *(int32_t *)get_rsp;
		printf("get_hmac_sharing_parameters (0x706): ioctl=%d status=%d\n", ret, st);
		if (ret != 0 || st != 0) return 1;
	}

	uint8_t params[64];
	memcpy(params, get_rsp + 4, 64);
	printf("  params[0..15]: ");
	for (int i = 0; i < 16; i++) printf("%02x", params[i]);
	printf("\n");

	/* 2. compute_shared_hmac (0x20f or 0x707) */
	uint8_t comp_req[12 + 64] = {};
	((uint32_t *)comp_req)[0] = (get_req[0] == 0x20e) ? 0x20f : 0x707;
	((uint32_t *)comp_req)[1] = 12; /* offset */
	((uint32_t *)comp_req)[2] = 1;  /* count */
	memcpy(comp_req + 12, params, 64);

	uint8_t comp_rsp[256] = {};
	ret = km_send(&km, comp_req, sizeof(comp_req), comp_rsp, sizeof(comp_rsp));
	st = *(int32_t *)comp_rsp;
	printf("compute_shared_hmac (0x%x): ioctl=%d status=%d off=%u len=%u\n",
	       ((uint32_t *)comp_req)[0], ret, st,
	       ((uint32_t *)comp_rsp)[1], ((uint32_t *)comp_rsp)[2]);
	if (ret != 0 || st != 0) return 1;

	/* 3. KEYMASTER_GET_AUTH_TOKEN_KEY (0x205, 2) */
	uint8_t key_req[64] = {};
	uint8_t key_rsp[960] = {};
	((uint32_t *)key_req)[0] = 0x205;
	((uint32_t *)key_req)[1] = 2;
	ret = km_send(&km, key_req, sizeof(key_req), key_rsp, sizeof(key_rsp));
	st = *(int32_t *)key_rsp;
	uint32_t key_off = ((uint32_t *)key_rsp)[1];
	uint32_t key_len = ((uint32_t *)key_rsp)[2];
	printf("KM_GET_AUTH_TOKEN_KEY (0x205, 2): ioctl=%d status=%d key_off=%u key_len=%u\n",
	       ret, st, key_off, key_len);
	if (ret != 0 || st != 0 || key_len == 0 || key_off + key_len > sizeof(key_rsp))
		return 1;

	/* 4. Pass encapsulated key to fpctzappfingerprint via (3, 5) */
	struct qsee_tee_session fpc;
	if (qsee_tee_open_by_name(NULL, "fpctzappfingerprint", &fpc) < 0) {
		perror("TEE_IOC_OPEN_SESSION(fpctzappfingerprint)");
		return 1;
	}
	uint32_t shm_len = 16 + key_len;
	if (shm_len < 0x58) shm_len = 0x58;
	uint8_t *shm = calloc(1, shm_len);
	uint8_t frsp[64] = {};
	((uint32_t *)shm)[0] = 3;
	((uint32_t *)shm)[1] = 5;
	((uint32_t *)shm)[3] = key_len;
	memcpy(shm + 16, key_rsp + key_off, key_len);

	ret = qsee_tee_invoke_shm(&fpc, shm, shm_len, 64, frsp,
				  sizeof(frsp));
	printf("FPC set_auth_token_key (3, 5): ioctl=%d rsp0=%d shm_status=%d\n",
	       ret, *(int32_t *)frsp, (int32_t)((uint32_t *)shm)[2]);
	free(shm);
	qsee_tee_close(&fpc);
	qsee_tee_close(&km);
	return 0;
}
