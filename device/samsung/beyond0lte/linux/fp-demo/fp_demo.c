// SPDX-License-Identifier: GPL-2.0-only
/*
 * Standalone FLOSS userspace demo for the Galaxy S10e (beyond0lte / Exynos 9820)
 * EGIS ET523 fingerprint sensor via Samsung TEEgris (/dev/tziwsock +
 * /dev/tziwshmem), without any proprietary userspace libraries (no libteecl.so,
 * no libbauthtzcommon.so, no Android bionic linker).
 *
 * Subcommands:
 *   fp_demo selftest [--ta PATH] [--calib PATH] [--type N]
 *   fp_demo enroll   [--ta PATH] [-u USER] [-b BIOINDEX] [-s STOREPATH]
 *                    [--template OUT] [--meta OUT] [--timeout SEC]
 *   fp_demo identify [--ta PATH] -t TEMPLATE [-m META] [-u USER]
 *                    [-s STOREPATH] [--timeout SEC]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define TA_DEFAULT_1	"/vendor/tee/00000000-0000-0000-0000-46494e474552"
#define TA_DEFAULT_2	"/tmp/fp-trustlet.bin"
#define CALIB_DEFAULT	"/tmp/calib.dat"
#define STORE_DEFAULT	"/data/vendor/biometrics/ta/dta"
#define TPL_MAX		0x3d400
#define META_MAX	0x1000
#define FINAL_BUF_SIZE	0x10a010
#define IOBUF_SIZE	0x20000c
#define POWER_CTRL_PATH	"/proc/fpdevctrl"

/* Standard Linux TEE subsystem (/dev/tee0) ioctls */
#define TEE_IOC_MAGIC			0xa4
#define TEE_IOCTL_UUID_LEN		16
#define TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT	7

struct tee_ioctl_param {
	uint64_t attr;
	uint64_t a;
	uint64_t b;
	uint64_t c;
};

struct tee_ioctl_open_session_arg {
	uint8_t uuid[TEE_IOCTL_UUID_LEN];
	uint8_t clnt_uuid[TEE_IOCTL_UUID_LEN];
	uint32_t clnt_login;
	uint32_t cancel_id;
	uint32_t session;
	uint32_t ret;
	uint32_t ret_origin;
	uint32_t num_params;
	struct tee_ioctl_param params[];
};

struct tee_ioctl_invoke_arg {
	uint32_t func;
	uint32_t session;
	uint32_t cancel_id;
	uint32_t ret;
	uint32_t ret_origin;
	uint32_t num_params;
	struct tee_ioctl_param params[];
};

struct tee_ioctl_close_session_arg {
	uint32_t session;
};

struct tee_ioctl_shm_register_data {
	uint64_t addr;
	uint64_t length;
	uint32_t flags;
	int32_t id;
};

struct tee_ioctl_buf_data {
	uint64_t buf_ptr;
	uint64_t buf_len;
};

#define TEE_IOC_OPEN_SESSION	_IOR(TEE_IOC_MAGIC, 2, struct tee_ioctl_buf_data)
#define TEE_IOC_INVOKE		_IOR(TEE_IOC_MAGIC, 3, struct tee_ioctl_buf_data)
#define TEE_IOC_CLOSE_SESSION	_IOR(TEE_IOC_MAGIC, 5, struct tee_ioctl_close_session_arg)
#define TEE_IOC_SHM_REGISTER	_IOWR(TEE_IOC_MAGIC, 9, struct tee_ioctl_shm_register_data)

enum {
	TA_CMD_PREPARE = 1,
	TA_CMD_ENROLL_INIT = 2,
	TA_CMD_ENROLL_DO = 3,
	TA_CMD_ENROLL_FINAL = 4,
	TA_CMD_IDENTIFY_INIT = 5,
	TA_CMD_IDENTIFY_DO = 6,
	TA_CMD_IDENTIFY_FINAL = 7,
	TA_CMD_CONTROL_OP = 12,
	TA_CMD_TYPE_CHECK = 16,
};

static int g_teefd = -1, g_shmfd = -1, g_iobuf_id = -1;
static uint32_t g_session;
static uint8_t *g_iobuf;

static uint8_t *calib_buf;
static uint32_t calib_len;
static const char *ta_path;
static const char *user_id = "User_0";
static const char *store_path = STORE_DEFAULT;

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int load_file(const char *path, uint8_t *buf, size_t max_len,
		     uint32_t *out_len)
{
	FILE *f = fopen(path, "rb");
	long sz;

	if (!f) {
		perror(path);
		return -1;
	}
	if (fseek(f, 0, SEEK_END) || (sz = ftell(f)) < 0 ||
	    fseek(f, 0, SEEK_SET)) {
		perror(path);
		fclose(f);
		return -1;
	}
	if ((size_t)sz > max_len) {
		fprintf(stderr, "%s: too large (%ld > %zu)\n",
			path, sz, max_len);
		fclose(f);
		return -1;
	}
	if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		perror(path);
		fclose(f);
		return -1;
	}
	fclose(f);
	if (out_len)
		*out_len = (uint32_t)sz;
	return 0;
}

static int save_file(const char *path, const uint8_t *buf, size_t len)
{
	FILE *f = fopen(path, "wb");

	if (!f) {
		perror(path);
		return -1;
	}
	if (len && fwrite(buf, 1, len, f) != len) {
		perror(path);
		fclose(f);
		return -1;
	}
	fclose(f);
	printf("saved %s (%zu bytes)\n", path, len);
	return 0;
}

static void common_close(void);

static int common_open(void)
{
	/* 00000000-0000-0000-0000-46494e474552 ("FINGER") */
	static const uint8_t uuid[TEE_IOCTL_UUID_LEN] = {
		0, 0, 0, 0, 0, 0, 0, 0,
		0, 0, 0x46, 0x49, 0x4e, 0x47, 0x45, 0x52
	};
	cpu_set_t cpuset;
	size_t map_sz = (IOBUF_SIZE + 4095) & ~4095ULL;
	struct tee_ioctl_shm_register_data reg = {0};
	uint8_t open_buf[sizeof(struct tee_ioctl_open_session_arg)] = {0};
	struct tee_ioctl_open_session_arg *open_arg =
		(struct tee_ioctl_open_session_arg *)open_buf;
	struct tee_ioctl_buf_data bd;

	CPU_ZERO(&cpuset);
	CPU_SET(0, &cpuset);
	(void)sched_setaffinity(0, sizeof(cpuset), &cpuset);

	g_teefd = open("/dev/tee0", O_RDWR);
	if (g_teefd < 0) {
		perror("/dev/tee0");
		return -1;
	}

	g_iobuf = mmap(NULL, map_sz, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (g_iobuf == MAP_FAILED) {
		perror("mmap(iobuf)");
		g_iobuf = NULL;
		goto err;
	}

	reg.addr = (uintptr_t)g_iobuf;
	reg.length = map_sz;
	g_shmfd = ioctl(g_teefd, TEE_IOC_SHM_REGISTER, &reg);
	if (g_shmfd < 0) {
		perror("TEE_IOC_SHM_REGISTER(iobuf)");
		goto err;
	}
	g_iobuf_id = reg.id;

	memcpy(open_arg->uuid, uuid, sizeof(uuid));
	open_arg->clnt_login = 0; /* TEE_IOCTL_LOGIN_PUBLIC */
	open_arg->num_params = 0;
	bd.buf_ptr = (uintptr_t)open_arg;
	bd.buf_len = sizeof(*open_arg);
	if (ioctl(g_teefd, TEE_IOC_OPEN_SESSION, &bd) < 0) {
		perror("TEE_IOC_OPEN_SESSION");
		goto err;
	}
	if (open_arg->ret) {
		fprintf(stderr, "open_session failed: res=0x%x origin=%u\n",
			open_arg->ret, open_arg->ret_origin);
		goto err;
	}
	g_session = open_arg->session;

	printf("TEE /dev/tee0 session open (session=%u iobuf_id=%d)\n",
	       g_session, g_iobuf_id);
	return 0;
err:
	common_close();
	return -1;
}

static void common_close(void)
{
	if (g_teefd >= 0 && g_session) {
		struct tee_ioctl_close_session_arg ca = { .session = g_session };

		(void)ioctl(g_teefd, TEE_IOC_CLOSE_SESSION, &ca);
		g_session = 0;
	}
	if (g_shmfd >= 0) {
		close(g_shmfd);
		g_shmfd = -1;
		g_iobuf_id = -1;
	}
	if (g_iobuf) {
		munmap(g_iobuf, (IOBUF_SIZE + 4095) & ~4095ULL);
		g_iobuf = NULL;
	}
	if (g_teefd >= 0) {
		close(g_teefd);
		g_teefd = -1;
	}
}

static int ta_invoke(uint32_t cmd_id)
{
	uint8_t buf[sizeof(struct tee_ioctl_invoke_arg) +
		    sizeof(struct tee_ioctl_param)] = {0};
	struct tee_ioctl_invoke_arg *arg = (struct tee_ioctl_invoke_arg *)buf;
	struct tee_ioctl_buf_data bd = {
		.buf_ptr = (uintptr_t)buf,
		.buf_len = sizeof(buf),
	};
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t echo_cmd;

	inw[0] = cmd_id;
	inw[1] = cmd_id;
	arg->func = cmd_id;
	arg->session = g_session;
	arg->num_params = 1;
	arg->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
	arg->params[0].a = 0;
	arg->params[0].b = IOBUF_SIZE;
	arg->params[0].c = (uint64_t)(uint32_t)g_iobuf_id;

	if (ioctl(g_teefd, TEE_IOC_INVOKE, &bd) < 0) {
		fprintf(stderr, "TA invoke(%u) ioctl: %s\n",
			cmd_id, strerror(errno));
		return -1;
	}
	if (arg->ret) {
		fprintf(stderr, "TA invoke(%u) tee_err=0x%x origin=%u\n",
			cmd_id, arg->ret, arg->ret_origin);
		return (int)arg->ret;
	}
	echo_cmd = *(uint32_t *)(g_iobuf + 0x100004);
	if (echo_cmd != cmd_id) {
		fprintf(stderr, "TA invoke(%u) echo mismatch: %u\n",
			cmd_id, echo_cmd);
		return 20;
	}
	return (int)*(uint32_t *)(g_iobuf + 0x200008);
}

static int ta_type_check(uint32_t *sensor_type)
{
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t *outw = (uint32_t *)(g_iobuf + 0x100008);
	int r;

	memset(g_iobuf, 0, IOBUF_SIZE);
	inw[2] = *sensor_type;
	r = ta_invoke(TA_CMD_TYPE_CHECK);
	*sensor_type = outw[1];
	return r;
}

static int ta_prepare(uint32_t *op, const uint8_t *calib, uint32_t clen,
		      uint8_t *out, uint32_t *outlen, uint32_t *word)
{
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t *outw = (uint32_t *)(g_iobuf + 0x100008);
	int r;

	memset(g_iobuf, 0, IOBUF_SIZE);
	inw[3] = *op;
	if (calib && clen <= 0xa000) {
		memcpy(g_iobuf + 0x10, calib, clen);
		*(uint32_t *)(g_iobuf + 0xa010) = clen;
	}
	r = ta_invoke(TA_CMD_PREPARE);
	*op = outw[0];
	if (word)
		*word = outw[2];
	if (outlen) {
		uint32_t l = *(uint32_t *)(g_iobuf + 0x10a014);

		*outlen = l;
		if (out && l <= 0xa000)
			memcpy(out, g_iobuf + 0x100014, l);
	}
	return r;
}

static int ta_enroll_init(uint32_t *op, const char *uid, uint32_t ulen,
			  uint32_t bio, uint32_t *out_bio, uint32_t flag,
			  const char *spath)
{
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t *outw = (uint32_t *)(g_iobuf + 0x100008);
	int r;

	memset(g_iobuf, 0, IOBUF_SIZE);
	inw[3] = *op;
	*(uint32_t *)(g_iobuf + 0x110) = bio;
	*(uint32_t *)(g_iobuf + 0x114) = flag;
	if (uid && ulen <= 0x100)
		memcpy(g_iobuf + 0x10, uid, ulen);
	if (spath && strlen(spath) <= 0x64)
		memcpy(g_iobuf + 0x118, spath, strlen(spath));
	r = ta_invoke(TA_CMD_ENROLL_INIT);
	*op = outw[0];
	if (out_bio)
		*out_bio = outw[1];
	return r;
}

static int ta_enroll_do(uint32_t *op, uint8_t *dobuf, uint32_t *dolen,
			uint32_t out3[3], uint32_t *out4, uint32_t *out5)
{
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t *outw = (uint32_t *)(g_iobuf + 0x100008);
	int r;

	memset(g_iobuf, 0, IOBUF_SIZE);
	inw[3] = *op;
	r = ta_invoke(TA_CMD_ENROLL_DO);
	*op = outw[0];
	if (out5)
		*out5 = outw[2];
	if (out4)
		*out4 = outw[3];
	if (out3) {
		out3[0] = outw[4];
		out3[1] = outw[6];
		out3[2] = outw[5];
	}
	if (dolen) {
		uint32_t l = *(uint32_t *)(g_iobuf + 0x13d424);

		*dolen = l;
		if (dobuf && l <= TPL_MAX)
			memcpy(dobuf, g_iobuf + 0x100024, l);
	}
	return r;
}

static int ta_enroll_final(uint32_t *op, uint8_t *final_buf, uint32_t *outword)
{
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t *outw = (uint32_t *)(g_iobuf + 0x100008);
	int r;

	memset(g_iobuf, 0, IOBUF_SIZE);
	inw[3] = *op;
	r = ta_invoke(TA_CMD_ENROLL_FINAL);
	*op = outw[0];
	if (outword)
		*outword = outw[2];
	if (final_buf) {
		uint32_t l = *(uint32_t *)(g_iobuf + 0x10a01c);

		*(uint32_t *)(final_buf + 0x10a008) = l;
		if (l <= 0xa000)
			memcpy(final_buf + 8, g_iobuf + 0x10001c, l);
	}
	return r;
}

static int ta_identify_init(uint32_t *op, const char *uid, uint32_t ulen,
			    const uint8_t *tpl, uint32_t tpl_len,
			    const uint8_t *meta, uint32_t meta_len,
			    uint32_t *idx, uint8_t *out, uint32_t *outlen,
			    const uint8_t *userinfo, const char *spath)
{
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t *outw = (uint32_t *)(g_iobuf + 0x100008);
	int r;

	memset(g_iobuf, 0, IOBUF_SIZE);
	inw[2] = idx ? *idx : 0;
	inw[3] = *op;
	if (uid && ulen <= 0x100)
		memcpy(g_iobuf + 0x10, uid, ulen);
	if (tpl && tpl_len && tpl_len <= TPL_MAX) {
		*(uint32_t *)(g_iobuf + 0x3d510) = tpl_len;
		memcpy(g_iobuf + 0x110, tpl, tpl_len);
	}
	if (meta && meta_len && meta_len <= 0x400) {
		*(uint32_t *)(g_iobuf + 0x3d914) = meta_len;
		memcpy(g_iobuf + 0x3d514, meta, meta_len);
	}
	if (spath && strlen(spath) <= 0x64)
		memcpy(g_iobuf + 0x3d95d, spath, strlen(spath));
	if (userinfo)
		memcpy(g_iobuf + 0x3d918, userinfo, 69);
	r = ta_invoke(TA_CMD_IDENTIFY_INIT);
	*op = outw[0];
	if (idx)
		*idx = outw[2];
	if (outlen) {
		uint32_t l = *(uint32_t *)(g_iobuf + 0x1001a4);

		*outlen = l;
		if (out && l < 0x190)
			memcpy(out, g_iobuf + 0x100014, l);
	}
	return r;
}

static int ta_identify_do(uint32_t *op, uint32_t out1[4], uint32_t *event,
			  uint8_t *out, uint32_t *outlen, uint32_t *out5,
			  uint8_t *userinfo)
{
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t *outw = (uint32_t *)(g_iobuf + 0x100008);
	int r;

	memset(g_iobuf, 0, IOBUF_SIZE);
	inw[2] = event ? *event : 0;
	inw[3] = *op;
	r = ta_invoke(TA_CMD_IDENTIFY_DO);
	*op = outw[0];
	if (out5)
		*out5 = outw[2];
	if (event)
		*event = outw[3];
	if (out1) {
		out1[0] = outw[4];
		out1[1] = outw[5];
	}
	if (outlen) {
		uint32_t l = *(uint32_t *)(g_iobuf + 0x13d440);

		*outlen = l;
		if (out && l <= TPL_MAX)
			memcpy(out, g_iobuf + 0x100040, l);
	}
	if (userinfo && *(uint32_t *)(g_iobuf + 0x14748d) == 1)
		memcpy(userinfo, g_iobuf + 0x147448, 69);
	return r;
}

static int ta_identify_final(uint32_t *op, uint8_t *final_buf,
			     uint32_t *outword)
{
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t *outw = (uint32_t *)(g_iobuf + 0x100008);
	int r;

	memset(g_iobuf, 0, IOBUF_SIZE);
	inw[3] = *op;
	r = ta_invoke(TA_CMD_IDENTIFY_FINAL);
	*op = outw[0];
	if (outword)
		*outword = outw[2];
	if (final_buf) {
		uint32_t l = *(uint32_t *)(g_iobuf + 0x10a01c);

		*(uint32_t *)(final_buf + 0x10a008) = l;
		if (l <= 0xa000)
			memcpy(final_buf + 8, g_iobuf + 0x10001c, l);
	}
	return r;
}

static int ta_control_op(uint32_t *op, const char *uid, const uint8_t *in_buf,
			 uint32_t in_len, uint8_t *out_buf, uint32_t *out_len)
{
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t *outw = (uint32_t *)(g_iobuf + 0x100008);
	int r;

	memset(g_iobuf, 0, IOBUF_SIZE);
	inw[3] = *op;
	if (uid)
		memcpy(g_iobuf + 0x10, uid, strnlen(uid, 256));
	*(uint32_t *)(g_iobuf + 0xfa110) = in_len;
	if (in_buf && in_len && in_len < 0xfa001)
		memcpy(g_iobuf + 0x110, in_buf, in_len);
	r = ta_invoke(TA_CMD_CONTROL_OP);
	*op = outw[0];
	if (out_len) {
		uint32_t l = *(uint32_t *)(g_iobuf + 0x1fa014);

		*out_len = l;
		if (out_buf && l < 0xfa001)
			memcpy(out_buf, g_iobuf + 0x100014, l);
	}
	return r;
}

static int ctrl_op(uint32_t cmd, const char *uid, const void *in_buf,
		   uint32_t in_len, void *out_buf, uint32_t *out_len,
		   const char *label)
{
	uint32_t op = cmd;
	uint32_t dummy_len = 0;
	uint32_t *plen = out_len ? out_len : &dummy_len;
	int r;

	r = ta_control_op(&op, uid, in_buf, in_len, out_buf, plen);
	printf("Control_OP %s (%u): ret=%d out_op=%u len=%u\n",
	       label, cmd, r, op, *plen);
	return r;
}

static void fp_power(int on)
{
	int fd = open(POWER_CTRL_PATH, O_WRONLY);
	char c = on ? '1' : '0';

	if (fd < 0) {
		perror(POWER_CTRL_PATH);
		return;
	}
	if (write(fd, &c, 1) != 1)
		perror(POWER_CTRL_PATH);
	close(fd);
}

static int wait_drdy_low(long long deadline_ms)
{
	int fd = open("/dev/mem", O_RDONLY | O_SYNC);
	volatile uint32_t *p;
	uint32_t val;

	if (fd < 0)
		return -1;
	p = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, fd, 0x15850000);
	if (p == MAP_FAILED) {
		close(fd);
		return -1;
	}
	while (now_ms() < deadline_ms) {
		val = p[0x24 / 4];
		if (!(val & (1u << 3))) {
			printf("DRDY low (gpa1=%#x)\n", val);
			munmap((void *)p, 0x1000);
			close(fd);
			return 0;
		}
		usleep(1000);
	}
	munmap((void *)p, 0x1000);
	close(fd);
	return 1;
}

static void fp_power_cycle(uint32_t wait_ms)
{
	if (!wait_ms)
		wait_ms = 15;
	if (wait_ms > 2000)
		wait_ms = 2000;
	if (ctrl_op(83, NULL, NULL, 0, NULL, NULL, "power-off"))
		printf("warning: Control_OP 83 failed\n");
	fp_power(0);
	usleep(wait_ms * 1000);
	fp_power(1);
	if (ctrl_op(84, NULL, NULL, 0, NULL, NULL, "power-on"))
		printf("warning: Control_OP 84 failed\n");
}

static int handle_op(uint32_t op, uint32_t out5, long long deadline)
{
	if (op == 62) {
		fp_power_cycle(out5);
		return 0;
	}
	if (op == 7) {
		usleep((out5 ? out5 : 100) * 1000);
		return 0;
	}
	if (op == 4) {
		int w = wait_drdy_low(deadline);

		if (w < 0) {
			usleep(20000);
			return 0;
		}
		return w;
	}
	if (op == 5 || op == 6 || op == 41 || op == 42 || op == 51)
		return 0;
	usleep(10000);
	return 0;
}

static int prepare_trustlet(uint32_t type_arg)
{
	uint8_t *out = calloc(1, 0xa000);
	uint32_t op, outlen, word, ty;
	int r;

	if (!out)
		return -1;

	ty = type_arg;
	r = ta_type_check(&ty);
	printf("Type_Check(%u): ret=%d sensor_type=%u\n", type_arg, r, ty);
	if (r) {
		free(out);
		return r;
	}

	for (int i = 0; i < 16; i++) {
		op = 1;
		outlen = 0;
		word = 0;
		r = ta_prepare(&op, calib_buf, calib_len, out, &outlen, &word);
		printf("Prepare[%d]: ret=%d op=%u len=%u word=%u\n",
		       i, r, op, outlen, word);
		if (r) {
			free(out);
			return r;
		}
		if (op == 0) {
			if (outlen > 0) {
				FILE *cf = fopen("/tmp/calib_gen.dat", "wb");
				if (cf) {
					fwrite(out, 1, outlen, cf);
					fclose(cf);
					printf("Prepare: saved %u bytes to /tmp/calib_gen.dat\n",
					       outlen);
				}
			}
			break;
		}
		if (op == 62)
			fp_power_cycle(word ? word : 15);
		else if (op == 7)
			usleep((word ? word : 100) * 1000);
	}

	free(out);
	return 0;
}

static int cmd_selftest(uint32_t type_arg)
{
	uint32_t iop = 0, ilen = 0, idx = 0xffffffff;
	uint8_t *iout = calloc(1, 0x1000);
	uint8_t *dobuf = calloc(1, TPL_MAX);
	uint8_t userinfo[128] = {0};
	uint32_t out3[3], out4, out5, dolen, eop;
	int r;

	if (common_open())
		return 1;
	r = prepare_trustlet(type_arg);
	if (r)
		goto out;

	eop = 1;
	r = ta_enroll_init(&eop, user_id, strlen(user_id), 1,
			   &out3[0], 7, store_path);
	printf("Enroll_Init: ret=%d op=%u bio=%u\n", r, eop, out3[0]);
	if (!r) {
		for (int i = 0; i < 4; i++) {
			uint32_t dop = 1;

			memset(out3, 0, sizeof(out3));
			out4 = out5 = dolen = 0;
			r = ta_enroll_do(&dop, dobuf, &dolen, out3,
					 &out4, &out5);
			printf("Enroll_Do[%d]: ret=%d op=%u "
			       "len=%u out3=%u,%u,%u out4=%#x out5=%u\n",
			       i, r, dop, dolen, out3[0], out3[1],
			       out3[2], out4, out5);
			if (r || dop == 0 || dop == 4)
				break;
			if (dop == 62)
				fp_power_cycle(out5);
			else
				usleep(10000);
		}
	}

	memset(iout, 0, 0x1000);
	memset(userinfo, 0, sizeof(userinfo));
	iop = 0;
	ilen = 0;
	idx = 0xffffffff;
	r = ta_identify_init(&iop, NULL, 0, NULL, 0, NULL, 0, &idx,
			     iout, &ilen, userinfo, store_path);
	printf("Identify_Init(empty): ret=%d op=%u len=%u index=%d\n",
	       r, iop, ilen, (int32_t)idx);
out:
	free(dobuf);
	free(iout);
	common_close();
	return r ? 1 : 0;
}

static int cmd_enroll(uint32_t bioindex, long timeout_s,
		      const char *tpl_out, const char *meta_out)
{
	uint8_t *dobuf = calloc(1, TPL_MAX + 0x20);
	uint8_t *meta = calloc(1, META_MAX);
	uint8_t *final = calloc(1, FINAL_BUF_SIZE);
	uint32_t out3[3], out4, out5, dolen = 0, op = 1, outword = 0;
	uint32_t meta_len = META_MAX, final_len = 0, progress = 0;
	long long deadline;
	int r = 0, enrolled = 0, saved_tpl = 0, saved_meta = 0;

	if (!dobuf || !meta || !final)
		return 1;
	if (common_open())
		goto fail;
	if (prepare_trustlet(4))
		goto fail;

	printf("Touch the fingerprint sensor now (timeout %ld s)...\n",
	       timeout_s);
	deadline = now_ms() + timeout_s * 1000LL;

	while (!enrolled && now_ms() < deadline) {
		op = 1;
		memset(out3, 0, sizeof(out3));
		out4 = out5 = 0;
		r = ta_enroll_init(&op, user_id, strlen(user_id),
				   bioindex, &out3[0], 7, store_path);
		printf("Enroll_Init(user=%s bio=%u): ret=%d op=%u out=%u\n",
		       user_id, bioindex, r, op, out3[0]);
		if (r)
			goto fail;

		while (now_ms() < deadline) {
			uint32_t dop = 1;

			memset(out3, 0, sizeof(out3));
			out4 = out5 = dolen = 0;
			r = ta_enroll_do(&dop, dobuf, &dolen, out3,
					 &out4, &out5);
			printf("Enroll_Do: ret=%d op=%u len=%u "
			       "out3=%u,%u,%u out4=%#x out5=%u\n",
			       r, dop, dolen, out3[0], out3[1], out3[2],
			       out4, out5);
			op = dop;
			if (r || op == 0)
				break;
			if (handle_op(op, out5, deadline) > 0)
				goto timed_out;
		}

		if (r == 0 && op == 0 && out3[0] == 100) {
			enrolled = 1;
			progress = 100;
			printf(">>> ENROLL COMPLETE: 100%% (template %u bytes) <<<\n",
			       dolen);
			break;
		}

		if ((r == 0 && op == 0) || r == 38 || r == 39 || r == 41) {
			if (r == 0) {
				progress = out3[0];
				printf(">>> Progress: %u%% (count=%u) — lift finger, then touch again <<<\n",
				       out3[0], out3[1]);
			} else {
				printf(">>> Capture retry (ret=%d, out4=%#x, progress=%u%%) — lift finger, then touch again <<<\n",
				       r, out4, progress);
			}

			while (now_ms() < deadline) {
				uint32_t fop = 1;

				memset(final, 0, FINAL_BUF_SIZE);
				outword = 0;
				r = ta_enroll_final(&fop, final, &outword);
				printf("Enroll_Final: ret=%d op=%u outword=%u\n",
				       r, fop, outword);
				if (r || fop == 0)
					break;
				if (handle_op(fop, outword, deadline) > 0)
					goto timed_out;
			}
			continue;
		}

		fprintf(stderr, "Enroll_Do failed: %d (out4=%#x)\n", r, out4);
		goto fail;
	}

timed_out:
	if (!enrolled) {
		fprintf(stderr, "enroll timed out at progress=%u%% op=%u\n",
			progress, op);
		goto fail;
	}

	if (dolen > TPL_MAX)
		dolen = TPL_MAX;
	if (dolen && tpl_out) {
		if (!save_file(tpl_out, dobuf, dolen))
			saved_tpl = 1;
	}

	meta_len = META_MAX;
	if (ctrl_op(45, user_id, NULL, 0, meta, &meta_len, "get-metadata")) {
		fprintf(stderr, "warning: metadata fetch failed\n");
	} else {
		printf("metadata length: %u\n", meta_len);
		if (meta_len && meta_out) {
			if (!save_file(meta_out, meta, meta_len))
				saved_meta = 1;
		}
		(void)ctrl_op(46, user_id, meta, meta_len, final, &final_len,
			      "metadata-final");
	}

	for (int i = 0; i < 16; i++) {
		uint32_t fop = 1;

		memset(final, 0, FINAL_BUF_SIZE);
		outword = 0;
		r = ta_enroll_final(&fop, final, &outword);
		final_len = *(uint32_t *)(final + 0x10a008);
		printf("Enroll_Final(done): ret=%d op=%u outword=%u hdr=%u,%u "
		       "payload_len=%u\n", r, fop, outword,
		       ((uint32_t *)final)[0], ((uint32_t *)final)[1],
		       final_len);
		if (r || fop == 0)
			break;
		if (fop == 62)
			fp_power_cycle(outword);
		else if (fop == 7)
			usleep((outword ? outword : 100) * 1000);
	}

	if (tpl_out && !saved_tpl)
		fprintf(stderr, "warning: no template saved\n");
	if (meta_out && !saved_meta)
		fprintf(stderr, "warning: no metadata saved\n");
	common_close();
	return (saved_tpl || !tpl_out) && (saved_meta || !meta_out) ? 0 : 1;
fail:
	common_close();
	return 1;
}

static int cmd_identify(const char *tpl_path, const char *meta_path,
			long timeout_s)
{
	uint8_t *tpl = calloc(1, TPL_MAX);
	uint8_t *meta = calloc(1, META_MAX);
	uint8_t *out = calloc(1, TPL_MAX + 0x20);
	uint8_t *final = calloc(1, FINAL_BUF_SIZE);
	uint8_t userinfo[128] = {0};
	uint32_t tpl_len = 0, meta_len = 0, op, outlen, idx, out5 = 0;
	uint32_t out1[4] = {0}, inout2 = 0, outword = 0, final_len = 0;
	long long deadline;
	int r, id_ret;

	if (!tpl || !meta || !out || !final)
		return 1;
	if (load_file(tpl_path, tpl, TPL_MAX, &tpl_len))
		goto fail;
	{
		int nonzero = 0;

		for (uint32_t j = 0; j < tpl_len; j++) {
			if (tpl[j]) {
				nonzero = 1;
				break;
			}
		}
		if (!tpl_len || !nonzero) {
			fprintf(stderr, "invalid empty/zero template: %s\n",
				tpl_path);
			goto fail;
		}
	}
	printf("template: %s (%u bytes)\n", tpl_path, tpl_len);
	if (meta_path) {
		if (load_file(meta_path, meta, META_MAX, &meta_len))
			goto fail;
		printf("metadata: %s (%u bytes)\n", meta_path, meta_len);
	}
	if (meta_len > 0x400) {
		printf("warning: truncating metadata to 1024 bytes "
		       "(Identify_Init limit)\n");
		meta_len = 0x400;
	}
	if (common_open())
		goto fail;
	if (prepare_trustlet(4))
		goto fail;

	memset(out, 0, TPL_MAX + 0x20);
	memset(userinfo, 0, sizeof(userinfo));
	userinfo[0] = 0xff; /* skip Android Keymaster HAT HMAC signing */
	op = 1;
	outlen = 0;
	idx = 0;
	r = ta_identify_init(&op, user_id, strlen(user_id),
			     tpl, tpl_len, meta, meta_len, &idx, out,
			     &outlen, userinfo, store_path);
	printf("Identify_Init(template): ret=%d op=%u len=%u index=%d\n",
	       r, op, outlen, (int32_t)idx);
	if (r)
		goto fail;
	if (!outlen) {
		fprintf(stderr, "Identify_Init decoded 0 templates "
			"(check -s STOREPATH / -u USER match enroll)\n");
		goto fail;
	}

	printf("Touch the fingerprint sensor now (timeout %ld s)...\n",
	       timeout_s);
	deadline = now_ms() + timeout_s * 1000LL;
	op = 1;
	while (now_ms() < deadline) {
		uint32_t dop = 1;

		memset(out1, 0, sizeof(out1));
		inout2 = 0;
		outlen = 0;
		out5 = 0;
		r = ta_identify_do(&dop, out1, &inout2, out, &outlen,
				   &out5, userinfo);
		printf("Identify_Do: ret=%d op=%u out1=%u,%u "
		       "event=%u len=%u out5=%u\n", r, dop,
		       out1[0], out1[1], inout2, outlen, out5);
		op = dop;
		if (r == 32) {
			printf(">>> NO MATCH (ret=32) <<<\n");
			break;
		}
		if (r) {
			fprintf(stderr, "Identify_Do failed: %d (event=%#x)\n",
				r, inout2);
			goto fail;
		}
		if (op == 0 || out1[0] || out1[1]) {
			printf(">>> MATCH! out1=%u,%u len=%u <<<\n",
			       out1[0], out1[1], outlen);
			break;
		}
		if (handle_op(op, out5, deadline) > 0)
			break;
	}
	id_ret = r;
	printf("identify loop ended at ret=%d op=%u out1=%u,%u\n",
	       id_ret, op, out1[0], out1[1]);
	if (id_ret == 0 && op != 0 && !out1[0] && !out1[1]) {
		fprintf(stderr, "identify timed out without a touch\n");
		goto fail;
	}

	{
		uint32_t meta_out_len = META_MAX;

		(void)ctrl_op(46, user_id, meta, meta_len, final,
			      &meta_out_len, "identify-notify");
	}
	for (int i = 0; i < 16; i++) {
		uint32_t fop = 1;

		memset(final, 0, FINAL_BUF_SIZE);
		outword = 0;
		r = ta_identify_final(&fop, final, &outword);
		final_len = *(uint32_t *)(final + 0x10a008);
		printf("Identify_Final: ret=%d op=%u outword=%u hdr=%u,%u "
		       "payload_len=%u\n", r, fop, outword,
		       ((uint32_t *)final)[0], ((uint32_t *)final)[1],
		       final_len);
		if (r || fop == 0)
			break;
		if (handle_op(fop, outword, deadline) > 0)
			break;
	}
	if (final_len && final_len <= META_MAX) {
		printf("final payload first bytes:");
		for (uint32_t i = 0; i < final_len && i < 32; i++)
			printf(" %02x", final[8 + i]);
		printf("\n");
	}
	common_close();
	return (id_ret || r) ? 1 : 0;
fail:
	common_close();
	return 1;
}

static uint32_t parse_u32(const char *s)
{
	uint32_t v = 0;

	if (!s)
		return 0;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
		while (*s) {
			int c = *s++;
			v <<= 4;
			if (c >= '0' && c <= '9')
				v += c - '0';
			else if (c >= 'a' && c <= 'f')
				v += c - 'a' + 10;
			else if (c >= 'A' && c <= 'F')
				v += c - 'A' + 10;
		}
		return v;
	}
	return (uint32_t)strtoul(s, NULL, 10);
}

static void usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  fp_demo selftest [--ta PATH] [--calib PATH] [--type N]\n"
		"  fp_demo enroll [--ta PATH] [-u USER] [-b BIOINDEX] [-s STOREPATH]\n"
		"                  [--template OUT] [--meta OUT] [--timeout SEC]\n"
		"  fp_demo identify [--ta PATH] -t TEMPLATE [-m META] [-u USER]\n"
		"                    [-s STOREPATH] [--timeout SEC]\n");
}

int main(int argc, char **argv)
{
	const char *calib_path = CALIB_DEFAULT;
	const char *tpl_path = NULL, *meta_path = NULL;
	uint32_t bioindex = 1, type_arg = 4;
	long timeout_s = 30;
	const char *cmd;
	int i;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2) {
		usage();
		return 2;
	}
	cmd = argv[1];
	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--ta") && i + 1 < argc)
			ta_path = argv[++i];
		else if (!strcmp(argv[i], "--calib") && i + 1 < argc)
			calib_path = argv[++i];
		else if (!strcmp(argv[i], "-u") && i + 1 < argc)
			user_id = argv[++i];
		else if (!strcmp(argv[i], "-b") && i + 1 < argc)
			bioindex = parse_u32(argv[++i]);
		else if (!strcmp(argv[i], "-s") && i + 1 < argc)
			store_path = argv[++i];
		else if ((!strcmp(argv[i], "-t") ||
			  !strcmp(argv[i], "--template")) && i + 1 < argc)
			tpl_path = argv[++i];
		else if ((!strcmp(argv[i], "-m") ||
			  !strcmp(argv[i], "--meta")) && i + 1 < argc)
			meta_path = argv[++i];
		else if (!strcmp(argv[i], "--timeout") && i + 1 < argc)
			timeout_s = strtol(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--type") && i + 1 < argc)
			type_arg = parse_u32(argv[++i]);
		else {
			usage();
			return 2;
		}
	}

	calib_buf = calloc(1, 0x10000);
	if (!calib_buf)
		return 1;
	if (load_file(calib_path, calib_buf, 0x10000, &calib_len))
		return 1;
	printf("calibration: %s (%u bytes)\n", calib_path, calib_len);

	if (!strcmp(cmd, "selftest"))
		return cmd_selftest(type_arg);
	if (!strcmp(cmd, "enroll"))
		return cmd_enroll(bioindex, timeout_s, tpl_path, meta_path);
	if (!strcmp(cmd, "identify")) {
		if (!tpl_path) {
			fprintf(stderr, "identify requires -t TEMPLATE\n");
			return 2;
		}
		return cmd_identify(tpl_path, meta_path, timeout_s);
	}
	usage();
	return 2;
}
