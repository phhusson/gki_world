/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal QSEECom-over-mainline-TEE client helper for OLSON tools.
 *
 * A QSEECom TA is represented by a TEE session opened with the
 * QSEECOM-TEE-0001 UUID on /dev/tee0.  Raw commands use TEE_IOC_INVOKE with
 * UBUF request/response parameters.  Legacy QSEECom SHM sends are exposed by
 * the qseecom driver as private TEE function 0xffff0003.
 */
#ifndef OLSON_QSEECOM_TEE_H
#define OLSON_QSEECOM_TEE_H

#include <errno.h>
#include <fcntl.h>
#include <linux/tee.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT	8
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT	9
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INOUT	10
#endif

#define QSEECOM_TEE_DEV_DEFAULT		"/dev/tee0"
#define QSEECOM_TEE_FUNC_SEND_SHM	0xffff0003u

struct qsee_tee_session {
	int fd;
	uint32_t session;
	uint32_t app_id;
};

struct qsee_tee_shm_args {
	uint32_t app_id;
	uint32_t shm_len;
	uint64_t shm_ptr;
	uint32_t req_len;
	uint32_t rsp_len;
	uint64_t rsp_ptr;
};

static const uint8_t qsee_tee_uuid[16] = {
	'Q', 'S', 'E', 'E', 'C', 'O', 'M', '-',
	'T', 'E', 'E', '-', '0', '0', '0', '1'
};

static inline uint32_t qsee_tee_get32(const void *p)
{
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline int qsee_tee_open_session_raw(const char *dev,
					    const void *buf, size_t buf_len,
					    uint32_t mdt_len,
					    struct qsee_tee_session *out)
{
	uint8_t argbuf[512];
	struct tee_ioctl_open_session_arg *oa = (void *)argbuf;
	struct tee_ioctl_param *op = (void *)(oa + 1);
	struct tee_ioctl_buf_data bd;
	int fd, r;

	if (!out)
		return -1;
	memset(out, 0, sizeof(*out));
	out->fd = -1;
	if (!dev || !*dev)
		dev = QSEECOM_TEE_DEV_DEFAULT;

	fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -1;

	memset(argbuf, 0, sizeof(argbuf));
	memcpy(oa->uuid, qsee_tee_uuid, sizeof(qsee_tee_uuid));
	oa->clnt_login = TEE_IOCTL_LOGIN_PUBLIC;
	oa->num_params = 3;
	op[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT;
	op[0].a = (uint64_t)(uintptr_t)buf;
	op[0].b = buf_len;
	op[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
	op[1].a = mdt_len;
	op[2].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;

	bd.buf_ptr = (uint64_t)(uintptr_t)argbuf;
	bd.buf_len = sizeof(*oa) + 3 * sizeof(*op);
	r = ioctl(fd, TEE_IOC_OPEN_SESSION, &bd);
	if (r < 0 || oa->ret != 0) {
		int saved = r < 0 ? errno : EIO;
		close(fd);
		errno = saved;
		return -1;
	}

	out->fd = fd;
	out->session = oa->session;
	out->app_id = (uint32_t)op[2].a;
	return 0;
}

static inline int qsee_tee_open_by_name(const char *dev, const char *name,
					struct qsee_tee_session *out)
{
	if (!name)
		return errno = EINVAL, -1;
	return qsee_tee_open_session_raw(dev, name, strlen(name) + 1, 0, out);
}

static inline int qsee_tee_open_image(const char *dev, const void *img,
				      size_t img_len, uint32_t mdt_len,
				      struct qsee_tee_session *out)
{
	return qsee_tee_open_session_raw(dev, img, img_len, mdt_len, out);
}

static inline int qsee_tee_invoke(struct qsee_tee_session *s,
				  const void *req, uint32_t req_len,
				  void *rsp, uint32_t rsp_len)
{
	uint8_t argbuf[256];
	struct tee_ioctl_invoke_arg *ia = (void *)argbuf;
	struct tee_ioctl_param *ip = (void *)(ia + 1);
	struct tee_ioctl_buf_data bd;
	int r;

	if (!s || s->fd < 0 || !req || !req_len || !rsp || !rsp_len)
		return errno = EINVAL, -1;

	memset(argbuf, 0, sizeof(argbuf));
	ia->func = req_len >= 4 ? qsee_tee_get32(req) : 0;
	ia->session = s->session;
	ia->num_params = 2;
	ip[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT;
	ip[0].a = (uint64_t)(uintptr_t)req;
	ip[0].b = req_len;
	ip[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT;
	ip[1].a = (uint64_t)(uintptr_t)rsp;
	ip[1].b = rsp_len;

	bd.buf_ptr = (uint64_t)(uintptr_t)argbuf;
	bd.buf_len = sizeof(*ia) + 2 * sizeof(*ip);
	r = ioctl(s->fd, TEE_IOC_INVOKE, &bd);
	if (r < 0)
		return -1;
	if (ia->ret) {
		errno = -(int32_t)ia->ret;
		return -1;
	}
	return 0;
}

static inline int qsee_tee_invoke_shm(struct qsee_tee_session *s,
				      void *shm, uint32_t shm_len,
				      uint32_t req_len,
				      void *rsp, uint32_t rsp_len)
{
	uint8_t argbuf[256];
	struct tee_ioctl_invoke_arg *ia = (void *)argbuf;
	struct tee_ioctl_param *ip = (void *)(ia + 1);
	struct tee_ioctl_buf_data bd;
	struct qsee_tee_shm_args args;
	int r;

	if (!s || s->fd < 0 || !shm || !shm_len || !rsp || !rsp_len)
		return errno = EINVAL, -1;

	memset(&args, 0, sizeof(args));
	args.app_id = s->app_id;
	args.shm_len = shm_len;
	args.shm_ptr = (uint64_t)(uintptr_t)shm;
	args.req_len = req_len ? req_len : 64;
	args.rsp_len = rsp_len;
	args.rsp_ptr = (uint64_t)(uintptr_t)rsp;

	memset(argbuf, 0, sizeof(argbuf));
	ia->func = QSEECOM_TEE_FUNC_SEND_SHM;
	ia->session = s->session;
	ia->num_params = 1;
	ip[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INOUT;
	ip[0].a = (uint64_t)(uintptr_t)&args;
	ip[0].b = sizeof(args);

	bd.buf_ptr = (uint64_t)(uintptr_t)argbuf;
	bd.buf_len = sizeof(*ia) + sizeof(*ip);
	r = ioctl(s->fd, TEE_IOC_INVOKE, &bd);
	if (r < 0)
		return -1;
	if (ia->ret) {
		errno = -(int32_t)ia->ret;
		return -1;
	}
	return 0;
}

static inline void qsee_tee_close(struct qsee_tee_session *s)
{
	if (!s || s->fd < 0)
		return;
	if (s->session) {
		struct tee_ioctl_close_session_arg ca = {
			.session = s->session,
		};
		ioctl(s->fd, TEE_IOC_CLOSE_SESSION, &ca);
	}
	close(s->fd);
	s->fd = -1;
	s->session = 0;
	s->app_id = 0;
}

#endif /* OLSON_QSEECOM_TEE_H */
