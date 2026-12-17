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

/* TEEgris /dev/tziwsock & /dev/tziwshmem ioctls */
#define TZ_IOC_MAGIC		'c'
#define TZIO_MEM_REGISTER	_IOW(TZ_IOC_MAGIC, 120, struct tzio_mem_register)
#define TZIO_UIWSOCK_CONNECT	_IOW(TZ_IOC_MAGIC, 130, int)
#define TZIO_UIWSOCK_SEND	_IOW(TZ_IOC_MAGIC, 132, int)
#define TZIO_UIWSOCK_RECV	_IOWR(TZ_IOC_MAGIC, 133, int)

struct tzio_mem_register {
	uint64_t size;
	uint32_t write;
} __attribute__((packed));

struct tz_uiwsock_connection {
	char name[256];
};

struct tz_uiwsock_data {
	uint64_t buffer;
	uint64_t size;
	uint32_t flags;
} __attribute__((packed));

struct tz_uuid {
	uint32_t time_low;
	uint16_t time_mid;
	uint16_t time_hi_and_version;
	uint8_t clock_seq_and_node[8];
} __attribute__((packed));

struct shared_buffer_description {
	uint32_t offset;
	uint32_t size;
	uint32_t id;
} __attribute__((packed));

struct entry_point_params {
	union {
		struct shared_buffer_description shmem;
		struct { uint32_t a, b; } val;
	};
} __attribute__((packed));

struct tee_operation {
	uint32_t tee_param_types;
	struct entry_point_params tee_params[4];
} __attribute__((packed));

struct cmd_request {
	uint32_t cmd;
	uint32_t serial;
} __attribute__((packed));

struct cmd_reply {
	struct cmd_request base;
	uint32_t result;
	uint32_t origin;
} __attribute__((packed));

struct cmd_reply_initialize_context {
	struct cmd_reply base;
	uint32_t ctx_id;
	uint32_t group_id;
} __attribute__((packed));

struct cmd_set_shmem_rights {
	struct cmd_request base;
	struct shared_buffer_description buf_desc;
} __attribute__((packed));

struct cmd_prepare_session {
	struct cmd_request base;
	struct tz_uuid ta_uuid;
	uint32_t ctx_id;
	struct shared_buffer_description buf_desc;
} __attribute__((packed));

struct cmd_open_session {
	struct cmd_request base;
	uint32_t conn_meth;
	char conn_data[17];
	uint32_t fips_enabled;
	struct tee_operation op;
	uint64_t cancel_time;
} __attribute__((packed));

struct cmd_reply_open_session {
	struct cmd_reply base;
	struct tz_uuid session_id;
	struct tee_operation op;
} __attribute__((packed));

struct cmd_invoke_command {
	struct cmd_request base;
	uint32_t tee_cmd_id;
	struct tee_operation op;
	uint64_t cancel_time;
} __attribute__((packed));

struct cmd_reply_invoke_command {
	struct cmd_reply base;
	struct tee_operation op;
} __attribute__((packed));

struct cmd_set_cluster {
	struct cmd_request base;
	uint32_t cluster;
} __attribute__((packed));

enum {
	CMD_INITIALIZE_CONTEXT = 1,
	CMD_FINALIZE_CONTEXT = 2,
	CMD_SET_SHMEM_RIGHTS = 3,
	CMD_PREPARE_SESSION = 4,
	CMD_OPEN_SESSION = 5,
	CMD_CLOSE_SESSION = 6,
	CMD_INVOKE_COMMAND = 7,
	CMD_SET_CLUSTER = 8,
	CMD_REPLY_INITIALIZE_CONTEXT = 12,
	CMD_REPLY_FINALIZE_CONTEXT = 13,
	CMD_REPLY_PREPARE_SESSION = 14,
	CMD_REPLY_SET_SHMEM_RIGHTS = 15,
	CMD_REPLY_OPEN_SESSION = 16,
	CMD_REPLY_CLOSE_SESSION = 17,
	CMD_REPLY_INVOKE_COMMAND = 18,
};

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

static int g_ctxfd = -1, g_sesfd = -1, g_iobuf_id = -1;
static uint32_t g_ctx_serial, g_ses_serial, g_ctx_id;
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

static int transact(int fd, const char *tag, const void *req, size_t req_len,
		    void *rep, size_t rep_len)
{
	struct tz_uiwsock_data d = {
		.buffer = (uint64_t)(uintptr_t)req,
		.size = req_len,
		.flags = 0,
	};

	if (ioctl(fd, TZIO_UIWSOCK_SEND, &d) < 0) {
		fprintf(stderr, "%s: send: %s\n", tag, strerror(errno));
		return -1;
	}
	memset(rep, 0, rep_len);
	d.buffer = (uint64_t)(uintptr_t)rep;
	d.size = rep_len;
	if (ioctl(fd, TZIO_UIWSOCK_RECV, &d) < 0) {
		fprintf(stderr, "%s: recv: %s\n", tag, strerror(errno));
		return -1;
	}
	return 0;
}

static int connect_iwd(const char *tag)
{
	struct tz_uiwsock_connection conn = {0};
	int fd = open("/dev/tziwsock", O_RDWR);

	if (fd < 0) {
		perror("/dev/tziwsock");
		return -1;
	}
	snprintf(conn.name, sizeof(conn.name), "socket://root_task_iwd_sock");
	if (ioctl(fd, TZIO_UIWSOCK_CONNECT, &conn) < 0) {
		fprintf(stderr, "%s connect: %s\n", tag, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static int common_open(void)
{
	const struct tz_uuid uuid = {
		0, 0, 0, { 0, 0, 0x46, 0x49, 0x4e, 0x47, 0x45, 0x52 }
	};
	cpu_set_t cpuset;
	uint8_t *ta_buf = NULL;
	uint32_t ta_len = 0;
	int mfd = -1, ifd = -1, ta_id = -1;
	size_t ta_map_sz;

	CPU_ZERO(&cpuset);
	CPU_SET(0, &cpuset);
	(void)sched_setaffinity(0, sizeof(cpuset), &cpuset);

	if (!ta_path) {
		ta_path = access(TA_DEFAULT_1, R_OK) == 0 ?
			  TA_DEFAULT_1 : TA_DEFAULT_2;
	}
	ta_buf = malloc(0x200000);
	if (!ta_buf)
		return -1;
	if (load_file(ta_path, ta_buf, 0x200000, &ta_len)) {
		free(ta_buf);
		return -1;
	}
	ta_map_sz = (ta_len + 4095) & ~4095ULL;
	printf("trustlet: %s (%u bytes)\n", ta_path, ta_len);

	g_ctx_serial = 0;
	g_ses_serial = 0;
	g_ctxfd = connect_iwd("ctx");
	if (g_ctxfd < 0)
		goto err;

	{
		struct cmd_request req = { CMD_INITIALIZE_CONTEXT, g_ctx_serial++ };
		struct cmd_reply_initialize_context rep;

		if (transact(g_ctxfd, "init_ctx", &req, sizeof(req),
			     &rep, sizeof(rep)) || rep.base.result) {
			fprintf(stderr, "init_ctx failed: 0x%x\n",
				rep.base.result);
			goto err;
		}
		g_ctx_id = rep.ctx_id;
	}

	mfd = open("/dev/tziwshmem", O_RDWR);
	if (mfd < 0) {
		perror("/dev/tziwshmem");
		goto err;
	}
	{
		struct tzio_mem_register mr = { .size = ta_len, .write = 0 };
		void *p;

		ta_id = ioctl(mfd, TZIO_MEM_REGISTER, &mr);
		if (ta_id < 0) {
			perror("TZIO_MEM_REGISTER(ta)");
			goto err;
		}
		p = mmap(NULL, ta_map_sz, PROT_READ | PROT_WRITE,
			 MAP_SHARED, mfd, 0);
		if (p == MAP_FAILED) {
			perror("mmap(ta)");
			goto err;
		}
		memcpy(p, ta_buf, ta_len);
		munmap(p, ta_map_sz);
	}
	free(ta_buf);
	ta_buf = NULL;

	{
		struct cmd_set_shmem_rights req = {
			{ CMD_SET_SHMEM_RIGHTS, g_ctx_serial++ },
			{ 0, ta_len, (uint32_t)ta_id }
		};
		struct cmd_reply rep;

		if (transact(g_ctxfd, "setrights(ta)", &req, sizeof(req),
			     &rep, sizeof(rep)) || rep.result) {
			fprintf(stderr, "setrights(ta) failed: 0x%x\n",
				rep.result);
			goto err;
		}
	}

	g_sesfd = connect_iwd("ses");
	if (g_sesfd < 0)
		goto err;

	{
		struct cmd_prepare_session req = {
			{ CMD_PREPARE_SESSION, g_ses_serial++ },
			uuid, g_ctx_id, { 0, ta_len, (uint32_t)ta_id }
		};
		struct cmd_reply rep;

		if (transact(g_sesfd, "prepare_ses", &req, sizeof(req),
			     &rep, sizeof(rep)) || rep.result) {
			fprintf(stderr, "prepare_ses failed: 0x%x\n",
				rep.result);
			goto err;
		}
	}
	close(mfd);
	mfd = -1;

	ifd = open("/dev/tziwshmem", O_RDWR);
	if (ifd < 0) {
		perror("/dev/tziwshmem(iobuf)");
		goto err;
	}
	{
		struct tzio_mem_register mr = { .size = IOBUF_SIZE, .write = 1 };

		g_iobuf_id = ioctl(ifd, TZIO_MEM_REGISTER, &mr);
		if (g_iobuf_id < 0) {
			perror("TZIO_MEM_REGISTER(iobuf)");
			goto err;
		}
		g_iobuf = mmap(NULL, IOBUF_SIZE, PROT_READ | PROT_WRITE,
			       MAP_SHARED, ifd, 0);
		if (g_iobuf == MAP_FAILED) {
			perror("mmap(iobuf)");
			g_iobuf = NULL;
			goto err;
		}
		close(ifd);
		ifd = -1;
	}

	{
		struct cmd_set_shmem_rights req = {
			{ CMD_SET_SHMEM_RIGHTS, g_ctx_serial++ },
			{ 0, IOBUF_SIZE, (uint32_t)g_iobuf_id }
		};
		struct cmd_reply rep;

		if (transact(g_ctxfd, "setrights(iobuf)", &req, sizeof(req),
			     &rep, sizeof(rep)) || rep.result) {
			fprintf(stderr, "setrights(iobuf) failed: 0x%x\n",
				rep.result);
			goto err;
		}
	}

	{
		struct cmd_open_session req = { .cancel_time = (uint64_t)-1 };
		struct cmd_reply_open_session rep;

		req.base.cmd = CMD_OPEN_SESSION;
		req.base.serial = g_ses_serial++;
		if (transact(g_sesfd, "open_ses", &req, sizeof(req),
			     &rep, sizeof(rep)) || rep.base.result) {
			fprintf(stderr, "open_ses failed: 0x%x\n",
				rep.base.result);
			goto err;
		}
	}

	{
		struct cmd_set_cluster req = {
			{ CMD_SET_CLUSTER, g_ses_serial++ }, 0
		};
		struct cmd_reply rep;

		(void)transact(g_sesfd, "setcluster", &req, sizeof(req),
			       &rep, sizeof(rep));
	}

	printf("TEEgris session open (ctx=%u iobuf_id=%d)\n",
	       g_ctx_id, g_iobuf_id);
	return 0;
err:
	free(ta_buf);
	if (mfd >= 0) close(mfd);
	if (ifd >= 0) close(ifd);
	return -1;
}

static void common_close(void)
{
	if (g_sesfd >= 0) {
		struct cmd_request req = { CMD_CLOSE_SESSION, g_ses_serial++ };
		struct cmd_reply rep;

		(void)transact(g_sesfd, "close_ses", &req, sizeof(req),
			       &rep, sizeof(rep));
		close(g_sesfd);
		g_sesfd = -1;
	}
	if (g_iobuf) {
		munmap(g_iobuf, IOBUF_SIZE);
		g_iobuf = NULL;
	}
	if (g_ctxfd >= 0) {
		struct cmd_request req = { CMD_FINALIZE_CONTEXT, g_ctx_serial++ };
		struct cmd_reply rep;

		(void)transact(g_ctxfd, "fini_ctx", &req, sizeof(req),
			       &rep, sizeof(rep));
		close(g_ctxfd);
		g_ctxfd = -1;
	}
}

static int ta_invoke(uint32_t cmd_id)
{
	struct cmd_invoke_command req = {
		.base = { CMD_INVOKE_COMMAND, g_ses_serial++ },
		.tee_cmd_id = cmd_id,
		.cancel_time = (uint64_t)-1,
	};
	struct cmd_reply_invoke_command rep;
	uint32_t *inw = (uint32_t *)g_iobuf;
	uint32_t echo_cmd;

	inw[0] = cmd_id;
	inw[1] = cmd_id;
	req.op.tee_param_types = 7; /* p0 = MEMREF_TEMP_INOUT */
	req.op.tee_params[0].shmem.offset = 0;
	req.op.tee_params[0].shmem.size = IOBUF_SIZE;
	req.op.tee_params[0].shmem.id = (uint32_t)g_iobuf_id;

	if (transact(g_sesfd, "invoke", &req, sizeof(req), &rep, sizeof(rep)))
		return -1;
	if (rep.base.result) {
		fprintf(stderr, "TA invoke(%u) tee_err=0x%x origin=%u\n",
			cmd_id, rep.base.result, rep.base.origin);
		return (int)rep.base.result;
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
			memcpy(out, g_iobuf + 0x100020, l);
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
		if (op == 0)
			break;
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
