/*
 * Qualcomm QSEECom Widevine OEMCrypto-TA backend for libqcom_wv.so.
 *
 * Targets the Motorola OLSON (3153243912) Widevine TA loaded via the
 * mainline Linux TEE subsystem (/dev/tee0): a TEE session with the
 * QSEECOM-TEE-0001 UUID is opened with TEE_IOC_OPEN_SESSION and TA
 * commands are sent with TEE_IOC_INVOKE.  QSEECom listener callbacks
 * (GPFS/RPMB) are serviced out-of-process by qcom-supplicant on the
 * privileged supplicant device (/dev/teepriv0).
 * Qualcomm TEE client specifics (session UUID, command layouts, TA load)
 * stay in this file.  The vendor-neutral wv_driver_* API is
 * implemented for integration with libwv.so / liboemcrypto.so.
 *
 * Command reference (from olson-abi-notes.md and live disassembly):
 *   0x61001 init        req=8     rsp=8
 *   0x61003 open        req=4     rsp=12
 *   0x61004 close       req=8     rsp=10
 *   0x61005 derive-keys req=0xa010 rsp=8
 *   0x61006 nonce       req=8     rsp=12
 *   0x61007 signature   req=0xa010 rsp=0x2c
 *   0x6100c wrap        req=0xa00c rsp=0x500c
 *   0x6100e validate    req=4     rsp=8
 *   0x6100f device-id   req=0x500c rsp=0x500c
 *   0x61010 key-data    req=8     rsp=0x500c
 *   0x61011 random      req=8     rsp=0x5008
 *   0x61012 rewrap-rsa  req=0xa0a4 rsp=0xa00c
 *   0x61013 load-rsa    req=0xa00c rsp=8
 *   0x61015 derive-sess req=0xf014 rsp=8
 *   0x61026 rsa-sign    req=0xa012 rsp=0xa00c
 *   0x6102b query-key-control req=0x2c rsp=0x1c
 *   0x6102a copy-buffer  req=0x1828 rsp=8  (type1 secure SG at +0x24)
 *   0x61036 decrypt-cenc req=0x1ce0 rsp=10
 *   0x61043 load-keys   req=0xc5cc rsp=10
 *   0x61044 select-key  req=0xa010 rsp=8
 *   0x6102c load-test-keybox req=4 rsp=8
 *   0x61016 max-sessions req=4 rsp=12
 */
#define _GNU_SOURCE
#include "wv_driver.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/tee.h>
#ifndef TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT	8
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT	9
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INOUT	10
#endif
#include <linux/types.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* Kernel-side DecryptCENC (host/non-secure out_type=0) request.  Shared ABI
 * with drivers/firmware/qcom/qcom_scm.h: struct qcom_scm_dec_cenc_tzmem. */
#define QSEECOM_DEC_CENC_MAX_ENTRIES 31
struct qseecom_dec_cenc_entry {
	uint32_t input_len;
	uint32_t is_encrypted;
	uint8_t iv[16];
	uint32_t block_offset;
	uint32_t output_offset;
	uint8_t subsample;
	uint8_t reserved[3];
};
struct qseecom_dec_cenc_tzmem {
	uint32_t app_id;
	uint32_t sid;
	uint32_t cipher_mode;
	uint32_t kid_len;
	uint8_t key_id[16];
	uint32_t entry_count;
	uint32_t input_len;
	uint32_t output_len;
	uint32_t use_wl;
	uint32_t out_type;
	uint32_t assign_vmid;
	uint32_t assign_flags;
	int32_t out_fd;
	uint32_t status;
	uint32_t pattern[3];
	uint64_t input_ptr;
	uint64_t output_ptr;
	uint64_t cmd_ptr;
	struct qseecom_dec_cenc_entry entries[QSEECOM_DEC_CENC_MAX_ENTRIES];
};

struct qseecom_copy_buf_tzmem {
	uint32_t app_id;
	uint32_t input_len;
	uint32_t output_len;
	uint32_t offset;
	uint32_t flags;
	int32_t out_fd;
	uint32_t status;
	uint64_t input_ptr;
	uint64_t output_ptr;
	uint64_t cmd_ptr;
};
#define QSEECOM_COPY_BUF_OUT_DMABUF (1u << 15)

/* TA image path and MDT length for the packed Widevine TA. */
#define WV_TA_PATH      "/tmp/fbx-widevine.qsee"
#define WV_TA_MDT_LEN   0x1bd0
#define WV_TA_APP_ID    4

static int g_fd = -1;
static uint32_t g_session;
static uint32_t g_app_id = WV_TA_APP_ID;
static int g_ta_loaded = 0;

/* ------------------------------------------------------------------ */
/* Recursive lock protecting the global TA state.                      */
/* ------------------------------------------------------------------ */
static pthread_mutex_t g_api_mutex;
static pthread_once_t g_api_once = PTHREAD_ONCE_INIT;

static void api_mutex_init(void)
{
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&g_api_mutex, &attr);
	pthread_mutexattr_destroy(&attr);
}

static void api_lock(void)
{
	pthread_once(&g_api_once, api_mutex_init);
	pthread_mutex_lock(&g_api_mutex);
}

static void api_unlock(void)
{
	pthread_mutex_unlock(&g_api_mutex);
}

struct api_guard {
	int locked;
};

static void api_guard_cleanup(struct api_guard *g)
{
	if (g->locked)
		api_unlock();
}

static struct api_guard api_enter(void)
{
	api_lock();
	struct api_guard g = { 1 };
	return g;
}

#define WV_LOCKED() \
	struct api_guard __api_guard __attribute__((cleanup(api_guard_cleanup))) = \
		api_enter()

/* Helpers to write little-endian values. */
static void put32le(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static void put64le(uint8_t *p, uint64_t v)
{
	for (int i = 0; i < 8; i++)
		p[i] = (uint8_t)(v >> (i * 8));
}

/* ------------------------------------------------------------------ */
/* Mainline TEE transport (/dev/tee0)                                  */
/* ------------------------------------------------------------------ */
static const uint8_t g_tee_uuid[16] = {
	'Q','S','E','E','C','O','M','-','T','E','E','-','0','0','0','1'
};
#define WV_TEE_FUNC_DEC_CENC 0xffff0001u
#define WV_TEE_FUNC_COPY_BUF 0xffff0002u

static int qsee_open(void)
{
	if (g_fd >= 0)
		return 0;
	const char *path = getenv("WV_TEE_PATH");
	if (!path || !*path)
		path = "/dev/tee0";
	g_fd = open(path, O_RDWR);
	if (g_fd < 0)
		return -1;
	return 0;
}

static int qsee_open_session(const void *img, size_t img_len, uint32_t mdt_len,
			     uint32_t *app_id_out)
{
	uint8_t buf[512];
	struct tee_ioctl_open_session_arg *oa = (void *)buf;
	struct tee_ioctl_param *op = (void *)(oa + 1);
	struct tee_ioctl_buf_data bd;
	int r;

	memset(buf, 0, sizeof(buf));
	memcpy(oa->uuid, g_tee_uuid, sizeof(oa->uuid));
	oa->clnt_login = TEE_IOCTL_LOGIN_PUBLIC;
	oa->num_params = 3;
	op[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT;
	op[0].a = (uint64_t)(uintptr_t)img;
	op[0].b = img_len;
	op[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
	op[1].a = mdt_len;
	op[2].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;
	bd.buf_ptr = (uint64_t)(uintptr_t)buf;
	bd.buf_len = sizeof(*oa) + 3 * sizeof(*op);
	r = ioctl(g_fd, TEE_IOC_OPEN_SESSION, &bd);
	if (r < 0 || oa->ret != 0)
		return -1;
	g_session = oa->session;
	if (app_id_out)
		*app_id_out = (uint32_t)op[2].a;
	return 0;
}

static int qsee_invoke(uint32_t func, void *req, size_t req_len,
		      void *rsp, size_t rsp_len)
{
	uint8_t buf[256];
	struct tee_ioctl_invoke_arg *ia = (void *)buf;
	struct tee_ioctl_param *ip = (void *)(ia + 1);
	struct tee_ioctl_buf_data bd;
	int r;

	memset(buf, 0, sizeof(buf));
	ia->func = func;
	ia->session = g_session;
	ia->num_params = 2;
	ip[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT;
	ip[0].a = (uint64_t)(uintptr_t)req;
	ip[0].b = req_len;
	ip[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT;
	ip[1].a = (uint64_t)(uintptr_t)rsp;
	ip[1].b = rsp_len;
	bd.buf_ptr = (uint64_t)(uintptr_t)buf;
	bd.buf_len = sizeof(*ia) + 2 * sizeof(*ip);
	r = ioctl(g_fd, TEE_IOC_INVOKE, &bd);
	if (r < 0 || ia->ret != 0)
		return -1;
	return 0;
}

static int qsee_invoke_tz(uint32_t func, void *uarg)
{
	uint8_t buf[256];
	struct tee_ioctl_invoke_arg *ia = (void *)buf;
	struct tee_ioctl_param *ip = (void *)(ia + 1);
	struct tee_ioctl_buf_data bd;
	int r;

	memset(buf, 0, sizeof(buf));
	ia->func = func;
	ia->session = g_session;
	ia->num_params = 1;
	ip[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INOUT;
	ip[0].a = (uint64_t)(uintptr_t)uarg;
	ip[0].b = 4096;
	bd.buf_ptr = (uint64_t)(uintptr_t)buf;
	bd.buf_len = sizeof(*ia) + sizeof(*ip);
	r = ioctl(g_fd, TEE_IOC_INVOKE, &bd);
	if (r < 0 || ia->ret != 0)
		return -1;
	return 0;
}

static int qsee_send(uint32_t cmd, size_t req_len, size_t rsp_len,
		     uint8_t *req, uint8_t *rsp)
{
	if (qsee_open() < 0)
		return -1;
	/* TA command IDs are 32-bit little-endian at req[0..3]. */
	put32le(req, cmd);
	return qsee_invoke(cmd, req, req_len, rsp, rsp_len);
}

static int qsee_load_ta(void)
{
	const char *path = WV_TA_PATH;
	int fd;
	off_t size;
	uint8_t *img;
	uint32_t app_id = 0;

	if (g_ta_loaded)
		return 0;
	if (qsee_open() < 0)
		return -1;

	/* First try an already-loaded TA by name (covers second process in boot). */
	{
		static const char name[] = "widevine";
		if (qsee_open_session(name, sizeof(name), 0, &app_id) == 0) {
			g_app_id = app_id;
			g_ta_loaded = 1;
			return 0;
		}
	}

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	size = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	if (size <= 0) {
		close(fd);
		return -1;
	}
	img = malloc(size);
	if (!img || read(fd, img, size) != size) {
		free(img);
		close(fd);
		return -1;
	}
	close(fd);

	if (qsee_open_session(img, (size_t)size, WV_TA_MDT_LEN, &app_id) < 0) {
		free(img);
		return -1;
	}
	free(img);
	g_app_id = app_id ? app_id : WV_TA_APP_ID;
	g_ta_loaded = 1;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Helper: read a file into a buffer                                   */
/* ------------------------------------------------------------------ */
static int read_file(const char *path, uint8_t *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;
	if (fd < 0)
		return -1;
	n = read(fd, buf, len);
	close(fd);
	if (n != (ssize_t)len)
		return -1;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */
int wv_driver_init(void)
{
	WV_LOCKED();
	if (qsee_open() < 0)
		return WV_ERR_GENERIC;
	if (qsee_load_ta() < 0)
		return WV_ERR_GENERIC;

	/* Send init command. */
	uint8_t req[8] = {0}, rsp[8] = {0};
	req[4] = 15; /* security level / init param */
	int r = qsee_send(0x61001, 8, 8, req, rsp);
	if (r < 0)
		return WV_ERR_GENERIC;
	return 0;
}

int wv_driver_terminate(void)
{
	WV_LOCKED();
	if (g_session && g_fd >= 0) {
		struct tee_ioctl_close_session_arg ca = { .session = g_session };
		ioctl(g_fd, TEE_IOC_CLOSE_SESSION, &ca);
		g_session = 0;
	}
	if (g_fd >= 0) {
		close(g_fd);
		g_fd = -1;
	}
	g_ta_loaded = 0;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Keybox handling                                                     */
/* ------------------------------------------------------------------ */
int wv_driver_install_keybox_file(const char *wrapped_path)
{
	WV_LOCKED();
	uint8_t raw[WV_KEYBOX_RAW_SIZE];
	if (read_file(wrapped_path, raw, sizeof(raw)) < 0)
		return WV_ERR_INVALID_ARGUMENT;
	return wv_driver_install_keybox(raw, sizeof(raw));
}

int wv_driver_install_keybox(const uint8_t *wrapped, size_t wrapped_len)
{
	WV_LOCKED();
	if (!wrapped || wrapped_len != WV_KEYBOX_RAW_SIZE)
		return WV_ERR_INVALID_ARGUMENT;

	/*
	 * OLSON 0x6100d OEMCrypto_Dash_InstallKeybox: raw 128-byte keybox at
	 * req+4, u32 length at req+0x5004, 8-byte response (cmd echo + status
	 * at rsp+4).  Use the larger (accepted) request/response buffers:
	 * exact table sizes 0x5008/8 are rejected by the SCM layer on OLSON.
	 * The TA writes the keybox to SFS keybox_lvl1.dat through the QSEECom
	 * listener stack.
	 */
	size_t req_len = 0xa00c, rsp_len = 0x500c;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) {
		free(req); free(rsp);
		return WV_ERR_GENERIC;
	}
	memcpy(req + 4, wrapped, wrapped_len);
	uint32_t kblen = (uint32_t)wrapped_len;
	memcpy(req + 0x5004, &kblen, 4);

	int r = qsee_send(0x6100d, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }
	uint32_t status;
	memcpy(&status, rsp + 4, 4);
	free(rsp);
	return (int)status;
}

int wv_driver_install_keybox_default(void)
{
	/* No default keybox on Qualcomm; caller must provide. */
	return WV_ERR_INVALID_ARGUMENT;
}

int wv_driver_wrap_keybox(const uint8_t *keybox, size_t keybox_len,
			  uint8_t *wrapped, size_t *wrapped_len)
{
	WV_LOCKED();
	if (!keybox || !wrapped || !wrapped_len || keybox_len != WV_KEYBOX_RAW_SIZE)
		return WV_ERR_INVALID_ARGUMENT;
	if (*wrapped_len < WV_KEYBOX_RAW_SIZE) {
		*wrapped_len = WV_KEYBOX_RAW_SIZE;
		return 7; /* OEMCrypto_ERROR_SHORT_BUFFER */
	}

	/*
	 * OLSON 0x6100c OEMCrypto_WrapKeybox: raw keybox at req+4, length at
	 * req+0x5004, optional wrapping-key length at req+0xa008 (0 = plain
	 * copy/wrap with no external key).  Wrapped bytes at rsp+4, output
	 * length at rsp+0x5004, status at rsp+0x5008.
	 */
	size_t req_len = 0xa00c, rsp_len = 0x500c;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }
	memcpy(req + 4, keybox, keybox_len);
	uint32_t kblen = (uint32_t)keybox_len;
	memcpy(req + 0x5004, &kblen, 4);
	uint32_t opt_key_len = 0;
	memcpy(req + 0xa008, &opt_key_len, 4);

	int r = qsee_send(0x6100c, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }
	uint32_t out_len, status;
	memcpy(&out_len, rsp + 0x5004, 4);
	memcpy(&status, rsp + 0x5008, 4);
	if (status != 0) { free(rsp); return (int)status; }
	if (out_len > *wrapped_len || out_len > WV_KEYBOX_WRAPPED_SIZE) {
		free(rsp); return 7;
	}
	memcpy(wrapped, rsp + 4, out_len);
	*wrapped_len = out_len;
	free(rsp);
	return 0;
}

int wv_driver_is_keybox_valid(void)
{
	WV_LOCKED();
	uint8_t req[4] = {0}, rsp[8] = {0};
	int r = qsee_send(0x6100e, 4, 8, req, rsp);
	if (r < 0)
		return WV_ERR_GENERIC;
	uint32_t status;
	memcpy(&status, rsp + 4, 4);
	/* wv_driver_* convention: 0 == valid/success. */
	return status == 0 ? 0 : (int)status;
}

int wv_driver_get_key_data(uint8_t *out, uint32_t *out_len)
{
	WV_LOCKED();
	if (!out || !out_len)
		return WV_ERR_INVALID_ARGUMENT;
	if (*out_len < WV_KEY_DATA_MAX) {
		*out_len = WV_KEY_DATA_MAX;
		return 7;
	}

	size_t req_len = 8, rsp_len = 0x500c;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }
	uint32_t cap = *out_len;
	memcpy(req + 4, &cap, 4);

	int r = qsee_send(0x61010, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }

	uint32_t len, status;
	memcpy(&len, rsp + 4, 4);
	memcpy(&status, rsp + 0x5008, 4);
	if (status != 0) { free(rsp); return (int)status; }
	if (len > *out_len) { free(rsp); return 7; }
	memcpy(out, rsp + 8, len);
	*out_len = len;
	free(rsp);
	return 0;
}

int wv_driver_get_device_id(uint8_t *out, uint32_t *out_len)
{
	WV_LOCKED();
	if (!out || !out_len)
		return WV_ERR_INVALID_ARGUMENT;
	if (*out_len < WV_DEVICE_ID_MAX) {
		*out_len = WV_DEVICE_ID_MAX;
		return 7;
	}

	size_t req_len = 8, rsp_len = 0x500c;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }
	uint32_t cap = *out_len;
	memcpy(req + 4, &cap, 4);

	int r = qsee_send(0x6100f, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }

	uint32_t len, status;
	memcpy(&len, rsp + 4, 4);
	memcpy(&status, rsp + 0x5008, 4);
	if (status != 0) { free(rsp); return (int)status; }
	if (len > *out_len) { free(rsp); return 7; }
	memcpy(out, rsp + 8, len);
	*out_len = len;
	free(rsp);
	return 0;
}

int wv_driver_get_random(uint8_t *out, uint32_t len)
{
	WV_LOCKED();
	if (!out || len == 0 || len > 0x5000)
		return WV_ERR_INVALID_ARGUMENT;

	size_t req_len = 8, rsp_len = 0x500c;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }
	memcpy(req + 4, &len, 4);

	int r = qsee_send(0x61011, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }

	/*
	 * 0x61011 response: random bytes at rsp+4 (up to 0x5000) and status
	 * at rsp+0x5004 (the TA does not return a separate output length).
	 */
	uint32_t status;
	memcpy(&status, rsp + 0x5004, 4);
	if (status != 0) { free(rsp); return (int)status; }
	memcpy(out, rsp + 4, len);
	free(rsp);
	return 0;
}

int wv_driver_load_test_rsa_key(void)
{
	WV_LOCKED();
	uint8_t req[4] = {0}, rsp[8] = {0};
	int r = qsee_send(0x6102c, 4, 8, req, rsp);
	if (r < 0)
		return WV_ERR_GENERIC;
	uint32_t status;
	memcpy(&status, rsp + 4, 4);
	return (int)status;
}

/* ------------------------------------------------------------------ */
/* Sessions and key derivation                                         */
/* ------------------------------------------------------------------ */
int wv_driver_open_session(uint32_t *sid)
{
	WV_LOCKED();
	if (!sid)
		return WV_ERR_INVALID_ARGUMENT;

	uint8_t req[4] = {0}, rsp[12] = {0};
	int r = qsee_send(0x61003, 4, 12, req, rsp);
	if (r < 0)
		return WV_ERR_GENERIC;
	uint32_t status;
	memcpy(&status, rsp + 8, 4);
	if (status != 0)
		return (int)status;
	memcpy(sid, rsp + 4, 4);
	return 0;
}

int wv_driver_close_session(uint32_t sid)
{
	WV_LOCKED();
	size_t req_len = 8, rsp_len = 10;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }
	memcpy(req + 4, &sid, 4);
	int r = qsee_send(0x61004, req_len, rsp_len, req, rsp);
	free(req); free(rsp);
	if (r < 0)
		return WV_ERR_GENERIC;
	return 0;
}

int wv_driver_generate_nonce(uint32_t sid, uint32_t *nonce)
{
	WV_LOCKED();
	if (!nonce)
		return WV_ERR_INVALID_ARGUMENT;

	uint8_t req[8] = {0}, rsp[12] = {0};
	memcpy(req + 4, &sid, 4);
	int r = qsee_send(0x61006, 8, 12, req, rsp);
	if (r < 0)
		return WV_ERR_GENERIC;
	uint32_t status;
	memcpy(&status, rsp + 8, 4);
	if (status != 0)
		return (int)status;
	memcpy(nonce, rsp + 4, 4);
	return 0;
}

int wv_driver_generate_derived_keys(uint32_t sid,
				    const uint8_t *mac_ctx, uint32_t mac_len,
				    const uint8_t *enc_ctx, uint32_t enc_len)
{
	WV_LOCKED();
	if (!mac_ctx || !enc_ctx)
		return WV_ERR_INVALID_ARGUMENT;

	size_t req_len = 0xa010, rsp_len = 8;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }
	memcpy(req + 4, &sid, 4);
	if (mac_len) memcpy(req + 8, mac_ctx, mac_len);
	memcpy(req + 0x5008, &mac_len, 4);
	if (enc_len) memcpy(req + 0x500c, enc_ctx, enc_len);
	memcpy(req + 0xa00c, &enc_len, 4);

	int r = qsee_send(0x61005, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }
	uint32_t status;
	memcpy(&status, rsp + 4, 4);
	free(rsp);
	return (int)status;
}

int wv_driver_generate_signature(uint32_t sid,
				 const uint8_t *msg, uint32_t msg_len,
				 uint8_t *sig, uint32_t *sig_len)
{
	WV_LOCKED();
	if (!msg || !sig || !sig_len)
		return WV_ERR_INVALID_ARGUMENT;
	if (*sig_len < WV_SIGNATURE_SIZE) {
		*sig_len = WV_SIGNATURE_SIZE;
		return 7;
	}

	size_t req_len = 0xa010, rsp_len = 0x2c;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }
	memcpy(req + 4, &sid, 4);
	if (msg_len) memcpy(req + 8, msg, msg_len);
	memcpy(req + 0xa008, &msg_len, 4);
	uint32_t sig_size = WV_SIGNATURE_SIZE;
	memcpy(req + 0xa00c, &sig_size, 4);

	int r = qsee_send(0x61007, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }

	uint32_t status;
	memcpy(&status, rsp + 0x28, 4);
	if (status != 0) { free(rsp); return (int)status; }
	uint16_t ta_sig_len;
	memcpy(&ta_sig_len, rsp + 0x24, 2);
	if (ta_sig_len > *sig_len) { free(rsp); return 7; }
	memcpy(sig, rsp + 4, ta_sig_len);
	*sig_len = ta_sig_len;
	free(rsp);
	return 0;
}

int wv_driver_derive_keys_from_session_key(
	uint32_t sid, const uint8_t *enc_session_key,
	size_t enc_session_key_len, const uint8_t *mac_ctx, size_t mac_len,
	const uint8_t *enc_ctx, size_t enc_ctx_len)
{
	WV_LOCKED();
	if (!enc_session_key || !mac_ctx || !enc_ctx)
		return WV_ERR_INVALID_ARGUMENT;

	size_t req_len = 0xf014, rsp_len = 8;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }
	memcpy(req + 4, &sid, 4);
	if (enc_session_key_len)
		memcpy(req + 8, enc_session_key, enc_session_key_len);
	uint32_t sk_len32 = (uint32_t)enc_session_key_len;
	memcpy(req + 0x5008, &sk_len32, 4);
	if (mac_len) memcpy(req + 0x500c, mac_ctx, mac_len);
	uint32_t mac_len32 = (uint32_t)mac_len;
	memcpy(req + 0xa00c, &mac_len32, 4);
	if (enc_ctx_len) memcpy(req + 0xa010, enc_ctx, enc_ctx_len);
	uint32_t enc_len32 = (uint32_t)enc_ctx_len;
	memcpy(req + 0xf010, &enc_len32, 4);

	int r = qsee_send(0x61015, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }
	uint32_t status;
	memcpy(&status, rsp + 4, 4);
	free(rsp);
	return (int)status;
}

/* ------------------------------------------------------------------ */
/* Content keys                                                        */
/* ------------------------------------------------------------------ */
int wv_driver_load_keys(uint32_t sid,
			const struct wv_load_keys_request *request)
{
	WV_LOCKED();
	if (!request || !request->message || !request->signature)
		return WV_ERR_INVALID_ARGUMENT;
	if (request->num_keys == 0 || request->num_keys > WV_MAX_KEYS)
		return WV_ERR_INVALID_ARGUMENT;

	size_t req_len = 0xc5cc, rsp_len = 10;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }

	memcpy(req + 4, &sid, 4);
	/* Message at req+8, length at req+0xa008 */
	if (request->message_len)
		memcpy(req + 8, request->message, request->message_len);
	memcpy(req + 0xa008, &request->message_len, 4);
	/* Signature at req+0xa00c, length at req+0xa02c */
	if (request->signature_len)
		memcpy(req + 0xa00c, request->signature, request->signature_len);
	uint32_t siglen = request->signature_len;
	memcpy(req + 0xa02c, &siglen, 4);
	/* Encrypted MAC key offsets/lengths */
	memcpy(req + 0xa030, &request->enc_mac_keys_iv_offset, 4);
	memcpy(req + 0xa034, &request->enc_mac_keys_offset, 4);
	/* Number of keys */
	memcpy(req + 0xa038, &request->num_keys, 4);

	/* Key objects at req+0xa03c, stride 0x30 (48 bytes).
	 * Layout: key_id_off(u64), key_id_len(u32), key_data_iv_off(u64),
	 *         key_data_off(u64), key_data_len(u32), key_control_iv_off(u64),
	 *         key_control_off(u64).  Total = 8+4+8+8+4+8+8 = 48.
	 */
	for (uint32_t i = 0; i < request->num_keys && i < WV_MAX_KEYS; i++) {
		const struct wv_key_object *k = &request->keys[i];
		uint8_t *p = req + 0xa03c + i * 0x30;
		put64le(p + 0x00, k->key_id_off);
		memcpy(p + 0x08, &k->key_id_len, 4);
		put64le(p + 0x0c, k->key_data_iv_off);
		put64le(p + 0x14, k->key_data_off);
		memcpy(p + 0x1c, &k->key_data_len, 4);
		put64le(p + 0x20, k->key_control_iv_off);
		put64le(p + 0x28, k->key_control_off);
	}

	/* Trailer fields */
	req[0xc5c6] = 0; /* encrypted MAC presence */
	memcpy(req + 0xc5c7, &(uint32_t){0}, 4);
	req[0xc5cb] = (uint8_t)request->license_type;
	memcpy(req + 0xc5c2, &request->pst_offset, 4);
	memcpy(req + 0xc5c3, &request->pst_length, 4);
	memcpy(req + 0xc5c8, &request->srm_offset, 4);

	int r = qsee_send(0x61043, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }
	uint32_t status;
	memcpy(&status, rsp + 4, 4);
	free(rsp);
	return (int)status;
}

int wv_driver_query_key_control(uint32_t sid, const uint8_t *key_id,
				uint32_t key_id_len, uint8_t *key_control,
				uint32_t *key_control_len)
{
	WV_LOCKED();
	if (!key_id || key_id_len > 16 || !key_control || !key_control_len)
		return WV_ERR_INVALID_ARGUMENT;
	if (*key_control_len < 16) {
		*key_control_len = 16;
		return 7; /* OEMCrypto_ERROR_SHORT_BUFFER */
	}

	size_t req_len = 0x2c, rsp_len = 0x1c;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }

	memcpy(req + 4, &sid, 4);
	memcpy(req + 8, key_id, key_id_len);
	memcpy(req + 0x28, &key_id_len, 4);

	int r = qsee_send(0x6102b, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }

	uint32_t out_len, status;
	memcpy(&out_len, rsp + 0x14, 4);
	memcpy(&status, rsp + 0x18, 4);
	if (status != 0) { free(rsp); return (int)status; }
	if (out_len > *key_control_len) { free(rsp); return 7; }
	memcpy(key_control, rsp + 4, out_len);
	*key_control_len = out_len;
	free(rsp);
	return 0;
}

int wv_driver_select_key(uint32_t sid, const uint8_t *key_id,
			 uint32_t key_id_len, uint32_t cipher_mode)
{
	WV_LOCKED();
	if (!key_id || key_id_len > 16)
		return WV_ERR_INVALID_ARGUMENT;

	size_t req_len = 0xa010, rsp_len = 8;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }

	memcpy(req + 4, &sid, 4);
	memcpy(req + 8, key_id, key_id_len);
	memcpy(req + 0xa008, &key_id_len, 4);
	memcpy(req + 0xa00c, &cipher_mode, 4);

	int r = qsee_send(0x61044, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }
	uint32_t status;
	memcpy(&status, rsp + 4, 4);
	free(rsp);
	return (int)status;
}

static int wv_driver_decrypt_cenc_common(const struct wv_cenc_entry *entries,
					 uint32_t count, uint32_t out_type,
					 uint32_t use_wl, uint32_t assign_vmid,
					 uint32_t assign_flags, int32_t out_fd,
					 uint32_t *rc_out)
{
	WV_LOCKED();
	if (!entries || count == 0 || count > WV_MAX_CENC_ENTRIES)
		return WV_ERR_INVALID_ARGUMENT;
	if (qsee_open() < 0)
		return WV_ERR_GENERIC;

	struct qseecom_dec_cenc_tzmem rq;
	memset(&rq, 0, sizeof(rq));

	const struct wv_cenc_entry *e = &entries[0];
	rq.app_id = g_app_id;
	rq.sid = e->sid;
	rq.cipher_mode = e->mode;
	rq.kid_len = 0; /* TA uses the key selected by SelectKey */
	rq.entry_count = count;
	rq.pattern[0] = e->pattern[0];
	rq.pattern[1] = e->pattern[1];
	rq.pattern[2] = e->pattern[2];
	rq.input_ptr = e->input_addr;
	rq.output_ptr = e->output_addr;
	rq.use_wl = use_wl;
	rq.out_type = out_type;
	rq.assign_vmid = assign_vmid;
	rq.assign_flags = assign_flags;
	rq.out_fd = out_fd;

	uint64_t in_total = 0, out_total = 0;
	for (uint32_t i = 0; i < count; i++) {
		const struct wv_cenc_entry *ent = &entries[i];
		if (!ent->input_len)
			return WV_ERR_INVALID_ARGUMENT;
		rq.entries[i].input_len = ent->input_len;
		rq.entries[i].is_encrypted = ent->is_encrypted ? 1 : 0;
		memcpy(rq.entries[i].iv, ent->iv, 16);
		rq.entries[i].block_offset = ent->block_offset;
		rq.entries[i].output_offset = (uint32_t)in_total;
		rq.entries[i].subsample = 0;
		in_total += ent->input_len;
		out_total += ent->output_len;
	}
	if (in_total > 0x400000 || out_total > 0x400000)
		return WV_ERR_INVALID_ARGUMENT;
	rq.input_len = (uint32_t)in_total;
	rq.output_len = (uint32_t)out_total;

	int r = qsee_invoke_tz(WV_TEE_FUNC_DEC_CENC, &rq);
	if (r < 0) {
		if (rc_out)
			*rc_out = 0xffffffffu;
		return WV_ERR_GENERIC;
	}
	if (rc_out)
		*rc_out = rq.status;
	return (int)rq.status;
}

int wv_driver_decrypt_cenc(const struct wv_cenc_entry *entries,
			   uint32_t count, uint32_t *rc_out)
{
	return wv_driver_decrypt_cenc_common(entries, count, 0, 0, 0, 0, -1,
					     rc_out);
}

int wv_driver_decrypt_cenc_secure(const struct wv_cenc_entry *entries,
				  uint32_t count, uint32_t out_type,
				  uint32_t use_wl, uint32_t assign_vmid,
				  uint32_t assign_flags, uint32_t *rc_out)
{
	return wv_driver_decrypt_cenc_common(entries, count, out_type, use_wl,
					     assign_vmid, assign_flags, -1,
					     rc_out);
}

/*
 * Decrypt CENC directly into a caller-supplied dma-buf (a V4L2 secure
 * bitstream OUTPUT buffer exported via VIDIOC_EXPBUF).  The buffer must
 * already be CP-owned and lowmem; kernel sets OUT_DMABUF and leaves it
 * CP-owned for Venus to consume.
 */
int wv_driver_decrypt_cenc_dmabuf(const struct wv_cenc_entry *entries,
				  uint32_t count, int32_t out_fd,
				  uint32_t *rc_out)
{
	return wv_driver_decrypt_cenc_common(entries, count, 1, 0, 0,
					     1u << 15, out_fd, rc_out);
}

/*
 * OEMCrypto_CopyBuffer (TA cmd 0x6102a) type-1 secure output: copy clear
 * bytes into a caller-supplied CP-owned dma-buf (e.g. a V4L2 secure bitstream
 * OUTPUT buffer exported with VIDIOC_EXPBUF).  The output remains CP-owned
 * for the secure decoder; only the input is registered as NS by the TA.
 */
int wv_driver_copy_to_secure(const uint8_t *input, uint32_t input_len,
			     int32_t out_fd, uint32_t output_len,
			     uint32_t offset, uint32_t *rc_out)
{
	WV_LOCKED();
	if (!input || !input_len || input_len > 0x400000 ||
	    !output_len || output_len > 0x400000 || out_fd < 0 ||
	    offset > output_len || input_len > output_len - offset)
		return WV_ERR_INVALID_ARGUMENT;
	if (qsee_open() < 0)
		return WV_ERR_GENERIC;

	struct qseecom_copy_buf_tzmem rq;
	memset(&rq, 0, sizeof(rq));
	rq.app_id = g_app_id;
	rq.input_len = input_len;
	rq.output_len = output_len;
	rq.offset = offset;
	rq.flags = QSEECOM_COPY_BUF_OUT_DMABUF;
	rq.out_fd = out_fd;
	rq.input_ptr = (uint64_t)(uintptr_t)input;

	int r = qsee_invoke_tz(WV_TEE_FUNC_COPY_BUF, &rq);
	if (r < 0) {
		if (rc_out)
			*rc_out = 0xffffffffu;
		return WV_ERR_GENERIC;
	}
	if (rc_out)
		*rc_out = rq.status;
	return (int)rq.status;
}

/* ------------------------------------------------------------------ */
/* Minimal protobuf helper for 0x61012 (ProvisioningResponse offsets)   */
/* ------------------------------------------------------------------ */
static int pb_read_varint(const uint8_t *buf, size_t len, size_t *pos,
			  uint64_t *out)
{
	uint64_t val = 0;
	unsigned shift = 0;
	while (*pos < len && shift <= 63) {
		uint8_t b = buf[(*pos)++];
		val |= (uint64_t)(b & 0x7f) << shift;
		if (!(b & 0x80)) {
			*out = val;
			return 0;
		}
		shift += 7;
	}
	return -1;
}

static int pb_find_bytes_field(const uint8_t *buf, size_t len,
			       uint32_t want, size_t *val_off, size_t *val_len)
{
	size_t pos = 0;
	while (pos < len) {
		uint64_t tag, v;
		if (pb_read_varint(buf, len, &pos, &tag))
			return -1;
		uint32_t field = (uint32_t)(tag >> 3);
		uint32_t wire = (uint32_t)(tag & 7);
		if (wire == 0) {
			if (pb_read_varint(buf, len, &pos, &v))
				return -1;
		} else if (wire == 1) {
			if (len - pos < 8)
				return -1;
			pos += 8;
		} else if (wire == 2) {
			if (pb_read_varint(buf, len, &pos, &v) || v > len - pos)
				return -1;
			if (field == want) {
				*val_off = pos;
				*val_len = (size_t)v;
				return 0;
			}
			pos += (size_t)v;
		} else if (wire == 5) {
			if (len - pos < 4)
				return -1;
			pos += 4;
		} else {
			return -1;
		}
	}
	return -1;
}

/* ------------------------------------------------------------------ */
/* RSA helpers                                                         */
/* ------------------------------------------------------------------ */
int wv_driver_rewrap_device_rsa_key(
	uint32_t sid, const uint8_t *msg, size_t msg_len,
	const uint8_t *sig, size_t sig_len, uint32_t nonce,
	const uint8_t *enc_key, size_t enc_key_len, const uint8_t iv[16],
	uint8_t *wrapped, size_t *wrapped_len)
{
	WV_LOCKED();
	if (!msg || !sig || !enc_key || !iv || !wrapped || !wrapped_len)
		return WV_ERR_INVALID_ARGUMENT;
	if (sig_len != 0x20 || msg_len > 0xa000 || enc_key_len == 0 ||
	    enc_key_len > msg_len || !iv)
		return WV_ERR_INVALID_ARGUMENT;

	/*
	 * OLSON 0x61012 OEMCrypto_RewrapDeviceRSAKey expects the response
	 * message at req+8, then fixed trailer fields:
	 *   +0xa008 message_length (u32)
	 *   +0xa00c signature (32 bytes)
	 *   +0xa08c signature_length (u32, must be 0x20)
	 *   +0xa090 nonce_offset (u32, into message bytes)
	 *   +0xa094 enc_rsa_key_offset (u32, into message bytes)
	 *   +0xa098 enc_rsa_key_length (u32)
	 *   +0xa09c iv_offset (u32, into message bytes)
	 *   +0xa0a0 output capacity (u32, copied to rsp+0xa004)
	 * The offsets point at the ProvisioningResponse sub-fields (field 4
	 * nonce, field 1 encrypted RSA key, field 2 IV).  The TA reads the
	 * 32-byte HMAC signature from req+0xa00c and checks it against the
	 * derived mac_key_server over message_length bytes at req+8.
	 */
	size_t nonce_off = 0, nonce_len = 0;
	size_t key_off = 0, key_len = 0;
	size_t iv_off = 0, iv_len = 0;
	if (pb_find_bytes_field(msg, msg_len, 4, &nonce_off, &nonce_len) ||
	    nonce_len != 4)
		return WV_ERR_BAD_RESPONSE;
	if (pb_find_bytes_field(msg, msg_len, 1, &key_off, &key_len) ||
	    key_len != enc_key_len || memcmp(msg + key_off, enc_key, key_len))
		return WV_ERR_BAD_RESPONSE;
	if (pb_find_bytes_field(msg, msg_len, 2, &iv_off, &iv_len) ||
	    iv_len != 16 || memcmp(msg + iv_off, iv, 16))
		return WV_ERR_BAD_RESPONSE;
	uint8_t nonce_le[4];
	memcpy(nonce_le, &nonce, 4);
	if (memcmp(msg + nonce_off, nonce_le, 4))
		return WV_ERR_BAD_RESPONSE;
	if (nonce_off + 4 > msg_len || key_off + 0x100 > msg_len ||
	    iv_off + 0x10 > msg_len)
		return WV_ERR_BAD_RESPONSE;

	/* QCOM wrapped opaque key = enc_rsa_key_len + 16-byte IV + 32-byte tag. */
	size_t needed = enc_key_len + 0x30;
	if (*wrapped_len < needed) {
		*wrapped_len = needed;
		return 7; /* OEMCrypto_ERROR_SHORT_BUFFER */
	}

	size_t req_len = 0xa0a4, rsp_len = 0xa00c;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }

	memcpy(req + 4, &sid, 4);
	if (msg_len) memcpy(req + 8, msg, msg_len);
	uint32_t msg_len32 = (uint32_t)msg_len;
	uint32_t sig_len32 = (uint32_t)sig_len;
	uint32_t nonce_off32 = (uint32_t)nonce_off;
	uint32_t key_off32 = (uint32_t)key_off;
	uint32_t key_len32 = (uint32_t)enc_key_len;
	uint32_t iv_off32 = (uint32_t)iv_off;
	uint32_t cap32 = (uint32_t)*wrapped_len;
	memcpy(req + 0xa008, &msg_len32, 4);
	memcpy(req + 0xa00c, sig, sig_len);
	memcpy(req + 0xa08c, &sig_len32, 4);
	memcpy(req + 0xa090, &nonce_off32, 4);
	memcpy(req + 0xa094, &key_off32, 4);
	memcpy(req + 0xa098, &key_len32, 4);
	memcpy(req + 0xa09c, &iv_off32, 4);
	memcpy(req + 0xa0a0, &cap32, 4);

	int r = qsee_send(0x61012, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }

	uint32_t out_len, status;
	memcpy(&out_len, rsp + 0xa004, 4);
	memcpy(&status, rsp + 0xa008, 4);
	if (status == 7) {
		*wrapped_len = out_len ? out_len : needed;
		free(rsp);
		return 7;
	}
	if (status != 0) { free(rsp); return (int)status; }
	if (needed > *wrapped_len) { free(rsp); return 7; }
	memcpy(wrapped, rsp + 4, needed);
	*wrapped_len = needed;
	free(rsp);
	return 0;
}

int wv_driver_load_device_rsa_key(uint32_t sid, const uint8_t *wrapped,
				  size_t wrapped_len)
{
	WV_LOCKED();
	if (!wrapped || wrapped_len > 0xa000)
		return WV_ERR_INVALID_ARGUMENT;

	size_t req_len = 0xa00c, rsp_len = 8;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }

	memcpy(req + 4, &sid, 4);
	if (wrapped_len) memcpy(req + 8, wrapped, wrapped_len);
	uint32_t wrapped_len32 = (uint32_t)wrapped_len;
	memcpy(req + 0xa008, &wrapped_len32, 4);

	int r = qsee_send(0x61013, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }
	uint32_t status;
	memcpy(&status, rsp + 4, 4);
	free(rsp);
	return (int)status;
}

int wv_driver_generate_rsa_signature(uint32_t sid, const uint8_t *msg,
				     size_t msg_len, uint8_t *sig,
				     size_t *sig_len, uint32_t algorithm)
{
	WV_LOCKED();
	if (!msg || !sig || !sig_len || msg_len > 0xa000)
		return WV_ERR_INVALID_ARGUMENT;
	if (*sig_len > 0x200)
		return WV_ERR_INVALID_ARGUMENT;
	if (*sig_len < 0x100) {
		*sig_len = 0x100;
		return 7; /* OEMCrypto_ERROR_SHORT_BUFFER */
	}

	size_t req_len = 0xa012, rsp_len = 0xa00c;
	uint8_t *req = calloc(1, req_len), *rsp = calloc(1, rsp_len);
	if (!req || !rsp) { free(req); free(rsp); return WV_ERR_GENERIC; }

	/*
	 * OLSON 0x61026 OEMCrypto_GenerateRSASignature:
	 *   +0xa008 message_length, +0xa00c output capacity,
	 *   +0xa010 0 = sign (1 = return required signature length only),
	 *   +0xa011 algorithm (1 = RSA-PSS, 2 = PKCS#1 v1.5).
	 * Response: signature at rsp+4, output length at rsp+0xa004,
	 * status at rsp+0xa008.
	 */
	uint32_t msg_len32 = (uint32_t)msg_len;
	uint32_t cap32 = (uint32_t)*sig_len;
	memcpy(req + 4, &sid, 4);
	if (msg_len) memcpy(req + 8, msg, msg_len);
	memcpy(req + 0xa008, &msg_len32, 4);
	memcpy(req + 0xa00c, &cap32, 4);
	req[0xa010] = 0; /* actual signing, not size query */
	req[0xa011] = (uint8_t)algorithm;

	int r = qsee_send(0x61026, req_len, rsp_len, req, rsp);
	free(req);
	if (r < 0) { free(rsp); return WV_ERR_GENERIC; }

	uint32_t out_len, status;
	memcpy(&out_len, rsp + 0xa004, 4);
	memcpy(&status, rsp + 0xa008, 4);
	if (status == 7) {
		*sig_len = out_len;
		free(rsp);
		return 7;
	}
	if (status != 0) { free(rsp); return (int)status; }
	if (out_len > *sig_len || out_len > 0x200) { free(rsp); return WV_ERR_BAD_RESPONSE; }
	memcpy(sig, rsp + 4, out_len);
	*sig_len = out_len;
	free(rsp);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Query helpers                                                       */
/* ------------------------------------------------------------------ */
int wv_driver_get_number_of_open_sessions(uint32_t *count)
{
	WV_LOCKED();
	if (!count)
		return WV_ERR_INVALID_ARGUMENT;
	/* No direct command; return 0 as placeholder. */
	*count = 0;
	return 0;
}

int wv_driver_get_max_sessions(uint32_t *count)
{
	WV_LOCKED();
	if (!count)
		return WV_ERR_INVALID_ARGUMENT;

	uint8_t req[4] = {0}, rsp[12] = {0};
	int r = qsee_send(0x61016, 4, 12, req, rsp);
	if (r < 0)
		return WV_ERR_GENERIC;
	uint32_t status;
	memcpy(&status, rsp + 8, 4);
	if (status != 0)
		return (int)status;
	memcpy(count, rsp + 4, 4);
	return 0;
}

int wv_driver_security_patch_level(uint8_t *level)
{
	WV_LOCKED();
	if (!level)
		return WV_ERR_INVALID_ARGUMENT;
	/* No direct command on this TA; return 0. */
	*level = 0;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Secure buffer physical address (Qualcomm: not applicable via APP_SEND) */
/* ------------------------------------------------------------------ */
int wv_driver_secure_buffer_phys(int fd, uint64_t *phys, uint32_t *size)
{
	/* Qualcomm QSEECom does not expose a direct phys lookup like Exynos SVP.
	 * For APP_SEND_SHM, the shared memory is at a fixed physical address. */
	if (phys)
		*phys = 0x9f400000ULL;
	if (size)
		*size = 0x400000;
	return 0;
}