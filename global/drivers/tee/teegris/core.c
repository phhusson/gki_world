// SPDX-License-Identifier: GPL-2.0-only
/*
 * Linux TEE subsystem driver for Samsung TEEgris.
 *
 * Exposes standard /dev/tee* (TEE_IOC_VERSION, TEE_IOC_SHM_ALLOC,
 * TEE_IOC_OPEN_SESSION, TEE_IOC_INVOKE, TEE_IOC_CLOSE_SESSION) on top
 * of the tzdev inter-world socket (tz_iwsock) and shared memory
 * (tzdev_mem_register) transport.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/tee_core.h>
#include <linux/tee_drv.h>
#include <linux/types.h>
#include <linux/vmalloc.h>
#include <linux/xarray.h>

#include "teec/iw_messages.h"
#include "tz_iwsock.h"
#include "tz_mem.h"
#include "tzdev.h"

#define TEEGRIS_NUM_PARAMS	4
#define TEEGRIS_SHM_RLS_TIMEOUT	msecs_to_jiffies(5000)

/* GlobalPlatform param types encoded in struct tee_operation.tee_param_types */
#define TEEGRIS_PARAM_NONE		0x0
#define TEEGRIS_PARAM_VALUE_INPUT	0x1
#define TEEGRIS_PARAM_VALUE_OUTPUT	0x2
#define TEEGRIS_PARAM_VALUE_INOUT	0x3
#define TEEGRIS_PARAM_MEMREF_INPUT	0x5
#define TEEGRIS_PARAM_MEMREF_OUTPUT	0x6
#define TEEGRIS_PARAM_MEMREF_INOUT	0x7
#define TEEGRIS_PARAM_TYPES(t0, t1, t2, t3) \
	((t0) | ((t1) << 4) | ((t2) << 8) | ((t3) << 12))

struct teegris_shm_wait {
	struct completion released;
	struct xarray *xa;
	void *vmap_addr;
	u32 id;
};

struct teegris_session {
	struct sock_desc *sock;
	struct mutex lock;
	u32 serial;
	u32 last_op_serial;
	void *ta_buf;
	u32 ta_shm_id;
	struct teegris_shm_wait ta_wait;
};

struct teegris_ctx {
	struct sock_desc *ctx_sock;
	struct mutex lock;
	u32 serial;
	u32 ctx_id;
	u32 group_id;
	struct xarray sessions;
};

static struct tee_device *teegris_teedev;
static struct tee_device *teegris_supp_teedev;
static DEFINE_XARRAY(teegris_shm_waits);

struct teegris_supp_req {
	struct list_head link;
	struct completion c;
	u32 func;
	u32 ret;
	u32 num_params;
	struct tee_param *params;
	bool in_queue;
};

struct device *teegris_get_dev(void)
{
	return teegris_teedev ? &teegris_teedev->dev : NULL;
}

static struct {
	struct mutex mutex;
	struct completion req_added;
	struct list_head reqs;
	struct teegris_supp_req *cur;
	struct task_struct *daemon_task;
	int ctx_count;
} teegris_supp;

/* SHA1("/vendor/bin/tzdaemon") formatted as UUIDv5 */
static const struct tz_uuid teegris_tzdaemon_uuid = {
	0x47116238, 0x5069, 0x5723,
	{ 0x9e, 0xa6, 0x08, 0x67, 0x60, 0xe6, 0x9f, 0x6f },
};

/* SHA1("/vendor/bin/tzts_daemon") formatted as UUIDv5 */
static const struct tz_uuid teegris_tzts_uuid = {
	0xe4ca7707, 0x9fd0, 0x5334,
	{ 0x98, 0xc1, 0x9b, 0xca, 0xce, 0xa8, 0x3a, 0xed },
};

/* Built-in Trusted Storage TA UUID: 00000005-0005-0005-0505-050505050505 */
static const struct tz_uuid teegris_ts_ta_uuid = {
	0x00000005, 0x0005, 0x0005,
	{ 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05 },
};

static struct sock_desc *teegris_connect_cred(const char *name,
					      const struct tz_uuid *uuid,
					      int tries)
{
	struct sock_desc *sd;
	int i, ret = -ECONNREFUSED;

	for (i = 0; i < tries && !kthread_should_stop(); i++) {
		sd = tz_iwsock_socket(1);
		if (IS_ERR(sd))
			return sd;
		tz_iwsock_set_cred_uuid(sd, uuid);
		ret = tz_iwsock_connect(sd, name, 0);
		if (!ret)
			return sd;
		tz_iwsock_release(sd);
		msleep(200);
	}
	return ERR_PTR(ret);
}

static int teegris_daemon_kthread(void *data __always_unused)
{
	struct sock_desc *root_sd = NULL, *ts_ctx = NULL, *ts_sess = NULL;
	struct sock_desc *acsd_sd = NULL;
	struct cmd_open_tzdaemon_connection tzd_req = {
		.base = { .cmd = CMD_OPEN_TZDAEMON_CONNECTION, .serial = 1 },
	};
	struct cmd_reply_open_tzdaemon_connection tzd_rep = {};
	struct cmd_initialize_context init_req = {
		.base = { .cmd = CMD_INITIALIZE_CONTEXT, .serial = 0 },
	};
	struct cmd_reply_initialize_context init_rep = {};
	struct cmd_prepare_session prep_req = {};
	struct cmd_prepare_session_reply prep_rep = {};
	struct cmd_open_session open_req = {};
	struct cmd_reply_open_session open_rep = {};
	ssize_t n;
	int i;

	root_sd = teegris_connect_cred(ROOT_TASK_SOCK, &teegris_tzdaemon_uuid, 50);
	if (IS_ERR(root_sd)) {
		pr_err("daemon: connect %s failed: %ld\n",
		       ROOT_TASK_SOCK, PTR_ERR(root_sd));
		root_sd = NULL;
		goto out;
	}

	n = tz_iwsock_write(root_sd, &tzd_req, sizeof(tzd_req), 0);
	if (n == sizeof(tzd_req))
		n = tz_iwsock_read(root_sd, &tzd_rep, sizeof(tzd_rep), 0);
	if (n != sizeof(tzd_rep) || tzd_rep.base.result) {
		pr_err("daemon: CMD_OPEN_TZDAEMON_CONNECTION failed n=%zd res=0x%x\n",
		       n, tzd_rep.base.result);
		goto out;
	}
	pr_info("daemon: root_task connection established\n");

	ts_ctx = teegris_connect_cred(ROOT_TASK_SOCK, &teegris_tzdaemon_uuid, 10);
	if (IS_ERR(ts_ctx)) {
		pr_err("daemon: TS ctx connect failed: %ld\n", PTR_ERR(ts_ctx));
		ts_ctx = NULL;
		goto out;
	}

	n = tz_iwsock_write(ts_ctx, &init_req, sizeof(init_req), 0);
	if (n == sizeof(init_req))
		n = tz_iwsock_read(ts_ctx, &init_rep, sizeof(init_rep), 0);
	if (n != sizeof(init_rep) || init_rep.base.result) {
		pr_err("daemon: TS INIT_CONTEXT failed n=%zd res=0x%x\n",
		       n, init_rep.base.result);
		goto out;
	}

	for (i = 0; i < 20 && !kthread_should_stop(); i++) {
		ts_sess = teegris_connect_cred(ROOT_TASK_SOCK,
					       &teegris_tzdaemon_uuid, 5);
		if (IS_ERR(ts_sess)) {
			ts_sess = NULL;
			msleep(200);
			continue;
		}
		memset(&prep_req, 0, sizeof(prep_req));
		prep_req.base.cmd = CMD_PREPARE_SESSION;
		prep_req.base.serial = 0;
		prep_req.ta_uuid = teegris_ts_ta_uuid;
		prep_req.ctx_id = init_rep.ctx_id;

		n = tz_iwsock_write(ts_sess, &prep_req, sizeof(prep_req), 0);
		if (n == sizeof(prep_req))
			n = tz_iwsock_read(ts_sess, &prep_rep, sizeof(prep_rep), 0);
		if (n == sizeof(prep_rep) && !prep_rep.base.result) {
			memset(&open_req, 0, sizeof(open_req));
			open_req.base.cmd = CMD_OPEN_SESSION;
			open_req.base.serial = 1;
			open_req.cancel_time = IWD_TIMEOUT_INFINITY;

			n = tz_iwsock_write(ts_sess, &open_req, sizeof(open_req), 0);
			if (n == sizeof(open_req))
				n = tz_iwsock_read(ts_sess, &open_rep, sizeof(open_rep), 0);
			if (n == sizeof(open_rep) && !open_rep.base.result) {
				pr_info("daemon: Trusted Storage TA session established\n");
				break;
			}
		}
		tz_iwsock_release(ts_sess);
		ts_sess = NULL;
		msleep(250);
	}

	acsd_sd = teegris_connect_cred("socket://acsd", &teegris_tzts_uuid, 50);
	if (IS_ERR(acsd_sd)) {
		pr_err("daemon: connect socket://acsd failed: %ld\n",
		       PTR_ERR(acsd_sd));
		acsd_sd = NULL;
	} else {
		pr_info("daemon: connected to socket://acsd\n");
	}

	while (!kthread_should_stop())
		msleep(500);

out:
	if (acsd_sd)
		tz_iwsock_release(acsd_sd);
	if (ts_sess)
		tz_iwsock_release(ts_sess);
	if (ts_ctx)
		tz_iwsock_release(ts_ctx);
	if (root_sd)
		tz_iwsock_release(root_sd);
	return 0;
}

static int teegris_supp_open(struct tee_context *ctx)
{
	mutex_lock(&teegris_supp.mutex);
	teegris_supp.ctx_count++;
	if (!teegris_supp.daemon_task) {
		struct task_struct *t = kthread_run(teegris_daemon_kthread,
						    NULL, "teegris-daemon");
		if (!IS_ERR(t))
			teegris_supp.daemon_task = t;
		else
			pr_warn("failed to start teegris-daemon kthread: %ld\n",
				PTR_ERR(t));
	}
	mutex_unlock(&teegris_supp.mutex);
	ctx->data = NULL;
	return 0;
}

static void teegris_supp_release(struct tee_context *ctx __always_unused)
{
	struct teegris_supp_req *req, *tmp;

	mutex_lock(&teegris_supp.mutex);
	teegris_supp.ctx_count--;
	if (teegris_supp.ctx_count <= 0) {
		struct task_struct *t = teegris_supp.daemon_task;

		teegris_supp.daemon_task = NULL;
		if (teegris_supp.cur) {
			teegris_supp.cur->ret = -EPIPE;
			complete(&teegris_supp.cur->c);
			teegris_supp.cur = NULL;
		}
		list_for_each_entry_safe(req, tmp, &teegris_supp.reqs, link) {
			list_del_init(&req->link);
			req->in_queue = false;
			req->ret = -EPIPE;
			complete(&req->c);
		}
		mutex_unlock(&teegris_supp.mutex);
		if (t)
			kthread_stop(t);
		return;
	}
	mutex_unlock(&teegris_supp.mutex);
}

static int teegris_supp_recv(struct tee_context *ctx __always_unused,
			     u32 *func, u32 *num_params,
			     struct tee_param *param)
{
	struct teegris_supp_req *req;
	u32 i;
	int ret;

	for (;;) {
		mutex_lock(&teegris_supp.mutex);
		if (!list_empty(&teegris_supp.reqs)) {
			req = list_first_entry(&teegris_supp.reqs,
					       struct teegris_supp_req, link);
			list_del_init(&req->link);
			req->in_queue = false;
			teegris_supp.cur = req;
			if (*num_params < req->num_params) {
				*num_params = req->num_params;
				teegris_supp.cur = NULL;
				list_add(&req->link, &teegris_supp.reqs);
				req->in_queue = true;
				mutex_unlock(&teegris_supp.mutex);
				return -EINVAL;
			}
			*func = req->func;
			*num_params = req->num_params;
			for (i = 0; i < req->num_params; i++)
				param[i] = req->params[i];
			mutex_unlock(&teegris_supp.mutex);
			return 0;
		}
		reinit_completion(&teegris_supp.req_added);
		mutex_unlock(&teegris_supp.mutex);

		ret = wait_for_completion_interruptible(&teegris_supp.req_added);
		if (ret)
			return ret;
	}
}

static int teegris_supp_send(struct tee_context *ctx __always_unused,
			     u32 ret, u32 num_params,
			     struct tee_param *param)
{
	struct teegris_supp_req *req;
	u32 i;

	mutex_lock(&teegris_supp.mutex);
	req = teegris_supp.cur;
	if (!req) {
		mutex_unlock(&teegris_supp.mutex);
		return -EINVAL;
	}
	teegris_supp.cur = NULL;
	req->ret = ret;
	for (i = 0; i < req->num_params && i < num_params; i++)
		req->params[i] = param[i];
	complete(&req->c);
	mutex_unlock(&teegris_supp.mutex);
	return 0;
}

/*
 * Submit a synchronous RPC request to userspace teegris-supplicant on
 * /dev/teepriv0. Returns 0 on success, -ENOTCONN if no supplicant is
 * connected, or the negative errno / supplicant return code.
 */
int teegris_supp_call(u32 func, u32 num_params, struct tee_param *params);
int teegris_supp_call(u32 func, u32 num_params, struct tee_param *params)
{
	struct teegris_supp_req req;
	int ret;

	if (num_params > TEEGRIS_NUM_PARAMS)
		return -EINVAL;

	init_completion(&req.c);
	INIT_LIST_HEAD(&req.link);
	req.func = func;
	req.ret = 0;
	req.num_params = num_params;
	req.params = params;

	mutex_lock(&teegris_supp.mutex);
	if (teegris_supp.ctx_count <= 0) {
		mutex_unlock(&teegris_supp.mutex);
		return -ENOTCONN;
	}
	list_add_tail(&req.link, &teegris_supp.reqs);
	req.in_queue = true;
	complete(&teegris_supp.req_added);
	mutex_unlock(&teegris_supp.mutex);

	ret = wait_for_completion_interruptible(&req.c);
	if (ret) {
		mutex_lock(&teegris_supp.mutex);
		if (req.in_queue) {
			list_del_init(&req.link);
			req.in_queue = false;
		} else if (teegris_supp.cur == &req) {
			teegris_supp.cur = NULL;
		}
		mutex_unlock(&teegris_supp.mutex);
		return ret;
	}

	return (int)req.ret;
}
EXPORT_SYMBOL_GPL(teegris_supp_call);

static void teegris_shm_release_cb(void *data)
{
	struct teegris_shm_wait *wait = data;

	if (wait)
		complete(&wait->released);
}

static int teegris_release_mem(u32 id, struct teegris_shm_wait *wait)
{
	int ret;

	if (!id)
		return 0;

	ret = tzdev_mem_release(id);
	if (!ret && wait) {
		if (!wait_for_completion_timeout(&wait->released,
						 TEEGRIS_SHM_RLS_TIMEOUT))
			pr_warn("timeout waiting for shm id %u release\n", id);
	}

	return ret;
}

static int teegris_transact(struct sock_desc *sd,
			    const void *req, size_t req_len,
			    void *rep, size_t rep_len)
{
	ssize_t n;

	if (!sd)
		return -ENOTCONN;

	n = tz_iwsock_write(sd, (void *)req, req_len, 0);
	if (n < 0)
		return (int)n;
	if ((size_t)n != req_len)
		return -EIO;

	memset(rep, 0, rep_len);
	n = tz_iwsock_read(sd, rep, rep_len, 0);
	if (n < 0)
		return (int)n;
	if ((size_t)n < sizeof(struct cmd_reply))
		return -EPROTO;

	return 0;
}

static struct sock_desc *teegris_connect_root(void)
{
	struct sock_desc *sd;
	int ret;

	sd = tz_iwsock_socket(1);
	if (IS_ERR(sd))
		return sd;

	ret = tz_iwsock_connect(sd, ROOT_TASK_SOCK, 0);
	if (ret) {
		tz_iwsock_release(sd);
		return ERR_PTR(ret);
	}

	return sd;
}

static int teegris_grant_shm_rights(struct teegris_ctx *tctx, u32 id, u32 size)
{
	struct cmd_set_shared_memory_rights req = {
		.buf_desc = {
			.offset = 0,
			.size = size,
			.id = id,
		},
	};
	struct cmd_reply_set_shared_memory_rights rep;
	int ret;

	mutex_lock(&tctx->lock);
	req.base.cmd = CMD_SET_SHMEM_RIGHTS;
	req.base.serial = tctx->serial++;
	ret = teegris_transact(tctx->ctx_sock, &req, sizeof(req),
			       &rep, sizeof(rep));
	mutex_unlock(&tctx->lock);

	if (ret)
		return ret;
	if (rep.base.base.cmd != CMD_REPLY_SET_SHMEM_RIGHTS)
		return -EPROTO;
	if (rep.base.result) {
		pr_err("SET_SHMEM_RIGHTS failed: id=%u res=0x%x origin=0x%x\n",
		       id, rep.base.result, rep.base.origin);
		return -EACCES;
	}

	return 0;
}

static void teegris_uuid_to_tz(tz_uuid_t *dst, const u8 src[TEE_IOCTL_UUID_LEN])
{
	dst->time_low = be32_to_cpup((__be32 *)&src[0]);
	dst->time_mid = be16_to_cpup((__be16 *)&src[4]);
	dst->time_hi_and_version = be16_to_cpup((__be16 *)&src[6]);
	memcpy(dst->clock_seq_and_node, &src[8], 8);
}

static int teegris_encode_params(const struct tee_param *params, u32 num_params,
				 struct tee_operation *op)
{
	u32 types[TEEGRIS_NUM_PARAMS] = {};
	u32 i;

	memset(op, 0, sizeof(*op));
	if (num_params > TEEGRIS_NUM_PARAMS)
		return -EINVAL;

	for (i = 0; i < num_params; i++) {
		const struct tee_param *p = &params[i];

		switch (p->attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) {
		case TEE_IOCTL_PARAM_ATTR_TYPE_NONE:
			types[i] = TEEGRIS_PARAM_NONE;
			break;
		case TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT:
			types[i] = TEEGRIS_PARAM_VALUE_INPUT;
			op->tee_params[i].val.a = lower_32_bits(p->u.value.a);
			op->tee_params[i].val.b = lower_32_bits(p->u.value.b);
			break;
		case TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT:
			types[i] = TEEGRIS_PARAM_VALUE_OUTPUT;
			break;
		case TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INOUT:
			types[i] = TEEGRIS_PARAM_VALUE_INOUT;
			op->tee_params[i].val.a = lower_32_bits(p->u.value.a);
			op->tee_params[i].val.b = lower_32_bits(p->u.value.b);
			break;
		case TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT:
		case TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_OUTPUT:
		case TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT:
			if (!p->u.memref.shm) {
				types[i] = TEEGRIS_PARAM_NONE;
				break;
			}
			if (!p->u.memref.shm->sec_world_id)
				return -EINVAL;
			if ((p->attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) ==
			    TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT)
				types[i] = TEEGRIS_PARAM_MEMREF_INPUT;
			else if ((p->attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) ==
				 TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_OUTPUT)
				types[i] = TEEGRIS_PARAM_MEMREF_OUTPUT;
			else
				types[i] = TEEGRIS_PARAM_MEMREF_INOUT;

			op->tee_params[i].shared_buffer_description.offset =
				lower_32_bits(p->u.memref.shm_offs);
			op->tee_params[i].shared_buffer_description.size =
				lower_32_bits(p->u.memref.size);
			op->tee_params[i].shared_buffer_description.id =
				lower_32_bits(p->u.memref.shm->sec_world_id);
			break;
		default:
			return -EINVAL;
		}
	}

	op->tee_param_types = TEEGRIS_PARAM_TYPES(types[0], types[1],
						  types[2], types[3]);
	return 0;
}

static void teegris_decode_params(const struct tee_operation *op,
				  struct tee_param *params, u32 num_params)
{
	u32 i;

	for (i = 0; i < num_params && i < TEEGRIS_NUM_PARAMS; i++) {
		struct tee_param *p = &params[i];

		switch (p->attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) {
		case TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT:
		case TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INOUT:
			p->u.value.a = op->tee_params[i].val.a;
			p->u.value.b = op->tee_params[i].val.b;
			break;
		case TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_OUTPUT:
		case TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT:
			if (p->u.memref.shm)
				p->u.memref.size =
					op->tee_params[i].shared_buffer_description.size;
			break;
		default:
			break;
		}
	}
}

static void teegris_get_version(struct tee_device *teedev __always_unused,
				struct tee_ioctl_version_data *vers)
{
	vers->impl_id = TEE_IMPL_ID_TEEGRIS;
	vers->impl_caps = 0;
	vers->gen_caps = TEE_GEN_CAP_GP | TEE_GEN_CAP_MEMREF_NULL;
}

static int teegris_ensure_ctx(struct teegris_ctx *tctx)
{
	struct cmd_initialize_context req = { .base = { CMD_INITIALIZE_CONTEXT, 0 } };
	struct cmd_reply_initialize_context rep;
	int ret;

	mutex_lock(&tctx->lock);
	if (tctx->ctx_sock) {
		mutex_unlock(&tctx->lock);
		return 0;
	}

	tctx->ctx_sock = teegris_connect_root();
	if (IS_ERR(tctx->ctx_sock)) {
		ret = PTR_ERR(tctx->ctx_sock);
		tctx->ctx_sock = NULL;
		mutex_unlock(&tctx->lock);
		return ret;
	}

	req.base.serial = tctx->serial++;
	ret = teegris_transact(tctx->ctx_sock, &req, sizeof(req),
			       &rep, sizeof(rep));
	if (ret)
		goto err_sock;

	if (rep.base.base.cmd != CMD_REPLY_INITIALIZE_CONTEXT) {
		ret = -EPROTO;
		goto err_sock;
	}
	if (rep.base.result) {
		pr_err("INITIALIZE_CONTEXT failed: res=0x%x origin=0x%x\n",
		       rep.base.result, rep.base.origin);
		ret = -EIO;
		goto err_sock;
	}

	tctx->ctx_id = rep.ctx_id;
	tctx->group_id = rep.group_id;
	mutex_unlock(&tctx->lock);
	return 0;

err_sock:
	tz_iwsock_release(tctx->ctx_sock);
	tctx->ctx_sock = NULL;
	mutex_unlock(&tctx->lock);
	return ret;
}

static int teegris_open(struct tee_context *ctx)
{
	struct teegris_ctx *tctx;

	tctx = kzalloc_obj(*tctx);
	if (!tctx)
		return -ENOMEM;

	mutex_init(&tctx->lock);
	xa_init_flags(&tctx->sessions, XA_FLAGS_ALLOC);

	ctx->data = tctx;
	return 0;
}

static void teegris_destroy_session(struct teegris_session *sess)
{
	if (sess->sock) {
		struct cmd_close_session req;
		struct cmd_reply_close_session rep;

		mutex_lock(&sess->lock);
		req.base.cmd = CMD_CLOSE_SESSION;
		req.base.serial = sess->serial++;
		(void)teegris_transact(sess->sock, &req, sizeof(req),
				       &rep, sizeof(rep));
		mutex_unlock(&sess->lock);

		tz_iwsock_release(sess->sock);
		sess->sock = NULL;
	}

	if (sess->ta_shm_id) {
		(void)teegris_release_mem(sess->ta_shm_id, &sess->ta_wait);
		sess->ta_shm_id = 0;
	}

	vfree(sess->ta_buf);
	sess->ta_buf = NULL;
	mutex_destroy(&sess->lock);
	kfree(sess);
}

static void teegris_cleanup_sessions(struct teegris_ctx *tctx)
{
	struct teegris_session *sess;
	unsigned long idx;

	xa_for_each(&tctx->sessions, idx, sess) {
		xa_erase(&tctx->sessions, idx);
		teegris_destroy_session(sess);
	}
}

static void teegris_close_context(struct tee_context *ctx)
{
	struct teegris_ctx *tctx = ctx->data;

	if (!tctx)
		return;

	/*
	 * Close sessions and finalize the SWd context while still running
	 * in the owning task's PID, since TEEgris validates client
	 * credentials on CMD_CLOSE_SESSION and CMD_FINALIZE_CONTEXT.
	 */
	teegris_cleanup_sessions(tctx);

	if (tctx->ctx_sock) {
		struct cmd_finalize_context req;
		struct cmd_reply_finalize_context rep;

		mutex_lock(&tctx->lock);
		req.base.cmd = CMD_FINALIZE_CONTEXT;
		req.base.serial = tctx->serial++;
		(void)teegris_transact(tctx->ctx_sock, &req, sizeof(req),
				       &rep, sizeof(rep));
		mutex_unlock(&tctx->lock);

		tz_iwsock_release(tctx->ctx_sock);
		tctx->ctx_sock = NULL;
	}
}

static void teegris_release(struct tee_context *ctx)
{
	struct teegris_ctx *tctx = ctx->data;

	if (!tctx)
		return;

	teegris_close_context(ctx);
	xa_destroy(&tctx->sessions);
	mutex_destroy(&tctx->lock);
	kfree(tctx);
	ctx->data = NULL;
}

static int teegris_load_ta(struct teegris_ctx *tctx,
			   struct teegris_session *sess,
			   const u8 uuid[TEE_IOCTL_UUID_LEN],
			   u32 *out_size)
{
	const struct firmware *fw = NULL;
	char path[64];
	size_t aligned_size;
	int ret, id;

	snprintf(path, sizeof(path), "teegris/%pUb.ta", uuid);
	ret = request_firmware(&fw, path, &teegris_teedev->dev);
	if (ret) {
		snprintf(path, sizeof(path), "teegris/%pUb", uuid);
		ret = request_firmware(&fw, path, &teegris_teedev->dev);
		if (ret) {
			pr_err("failed to load TA firmware %pUb: %d\n", uuid, ret);
			return ret;
		}
	}

	aligned_size = PAGE_ALIGN(fw->size);
	sess->ta_buf = vzalloc(aligned_size);
	if (!sess->ta_buf) {
		release_firmware(fw);
		return -ENOMEM;
	}

	memcpy(sess->ta_buf, fw->data, fw->size);
	*out_size = (u32)fw->size;
	release_firmware(fw);

	init_completion(&sess->ta_wait.released);
	id = tzdev_mem_register(sess->ta_buf, aligned_size, 0,
				teegris_shm_release_cb, &sess->ta_wait);
	if (id < 0) {
		vfree(sess->ta_buf);
		sess->ta_buf = NULL;
		return id;
	}

	sess->ta_shm_id = (u32)id;
	ret = teegris_grant_shm_rights(tctx, sess->ta_shm_id, *out_size);
	if (ret) {
		(void)teegris_release_mem(sess->ta_shm_id, &sess->ta_wait);
		sess->ta_shm_id = 0;
		vfree(sess->ta_buf);
		sess->ta_buf = NULL;
		return ret;
	}

	return 0;
}

static int teegris_open_session(struct tee_context *ctx,
				struct tee_ioctl_open_session_arg *arg,
				struct tee_param *param)
{
	struct teegris_ctx *tctx = ctx->data;
	struct teegris_session *sess;
	struct cmd_prepare_session prep_req = {};
	struct cmd_prepare_session_reply prep_rep;
	struct cmd_open_session open_req = {};
	struct cmd_reply_open_session open_rep;
	u32 ta_size = 0;
	u32 sess_id;
	int ret;

	ret = teegris_ensure_ctx(tctx);
	if (ret)
		return ret;

	sess = kzalloc_obj(*sess);
	if (!sess)
		return -ENOMEM;
	mutex_init(&sess->lock);

	ret = teegris_load_ta(tctx, sess, arg->uuid, &ta_size);
	if (ret)
		goto err_free;

	sess->sock = teegris_connect_root();
	if (IS_ERR(sess->sock)) {
		ret = PTR_ERR(sess->sock);
		sess->sock = NULL;
		goto err_destroy;
	}

	prep_req.base.cmd = CMD_PREPARE_SESSION;
	prep_req.base.serial = sess->serial++;
	teegris_uuid_to_tz(&prep_req.ta_uuid, arg->uuid);
	prep_req.ctx_id = tctx->ctx_id;
	prep_req.buf_desc.offset = 0;
	prep_req.buf_desc.size = ta_size;
	prep_req.buf_desc.id = sess->ta_shm_id;

	ret = teegris_transact(sess->sock, &prep_req, sizeof(prep_req),
			       &prep_rep, sizeof(prep_rep));
	if (ret)
		goto err_destroy;
	if (prep_rep.base.base.cmd != CMD_REPLY_PREPARE_SESSION) {
		ret = -EPROTO;
		goto err_destroy;
	}
	if (prep_rep.base.result) {
		arg->ret = prep_rep.base.result;
		arg->ret_origin = prep_rep.base.origin;
		teegris_destroy_session(sess);
		return 0;
	}

	open_req.base.cmd = CMD_OPEN_SESSION;
	open_req.base.serial = sess->serial++;
	open_req.conn_meth = arg->clnt_login;
	open_req.cancel_time = IWD_TIMEOUT_INFINITY;
	ret = teegris_encode_params(param, arg->num_params, &open_req.op);
	if (ret)
		goto err_destroy;

	ret = teegris_transact(sess->sock, &open_req, sizeof(open_req),
			       &open_rep, sizeof(open_rep));
	if (ret)
		goto err_destroy;
	if (open_rep.base.base.cmd != CMD_REPLY_OPEN_SESSION) {
		ret = -EPROTO;
		goto err_destroy;
	}

	arg->ret = open_rep.base.result;
	arg->ret_origin = open_rep.base.origin;
	if (open_rep.base.result) {
		teegris_destroy_session(sess);
		return 0;
	}

	teegris_decode_params(&open_rep.op, param, arg->num_params);

	ret = xa_alloc(&tctx->sessions, &sess_id, sess, xa_limit_32b, GFP_KERNEL);
	if (ret)
		goto err_destroy;

	arg->session = sess_id;
	return 0;

err_destroy:
	teegris_destroy_session(sess);
	return ret;

err_free:
	mutex_destroy(&sess->lock);
	kfree(sess);
	return ret;
}

static int teegris_close_session(struct tee_context *ctx, u32 session)
{
	struct teegris_ctx *tctx = ctx->data;
	struct teegris_session *sess;

	sess = xa_erase(&tctx->sessions, session);
	if (!sess)
		return -EINVAL;

	teegris_destroy_session(sess);
	return 0;
}

static int teegris_invoke_func(struct tee_context *ctx,
			       struct tee_ioctl_invoke_arg *arg,
			       struct tee_param *param)
{
	struct teegris_ctx *tctx = ctx->data;
	struct teegris_session *sess;
	struct cmd_invoke_command req = {};
	struct cmd_reply_invoke_command rep;
	int ret;

	sess = xa_load(&tctx->sessions, arg->session);
	if (!sess)
		return -EINVAL;

	req.tee_cmd_id = arg->func;
	req.cancel_time = IWD_TIMEOUT_INFINITY;
	ret = teegris_encode_params(param, arg->num_params, &req.op);
	if (ret)
		return ret;

	mutex_lock(&sess->lock);
	req.base.cmd = CMD_INVOKE_COMMAND;
	sess->last_op_serial = sess->serial;
	req.base.serial = sess->serial++;
	ret = teegris_transact(sess->sock, &req, sizeof(req),
			       &rep, sizeof(rep));
	mutex_unlock(&sess->lock);

	if (ret)
		return ret;
	if (rep.base.base.cmd != CMD_REPLY_INVOKE_COMMAND)
		return -EPROTO;

	arg->ret = rep.base.result;
	arg->ret_origin = rep.base.origin;
	teegris_decode_params(&rep.op, param, arg->num_params);
	return 0;
}

static int teegris_cancel_req(struct tee_context *ctx,
			      u32 cancel_id __always_unused, u32 session)
{
	struct teegris_ctx *tctx = ctx->data;
	struct teegris_session *sess;
	struct cmd_cancellation req = {};
	struct cmd_reply rep;
	int ret;

	sess = xa_load(&tctx->sessions, session);
	if (!sess)
		return -EINVAL;

	mutex_lock(&sess->lock);
	req.base.cmd = CMD_CANCELLATION;
	req.base.serial = sess->serial++;
	req.op_serial = sess->last_op_serial;
	ret = teegris_transact(sess->sock, &req, sizeof(req),
			       &rep, sizeof(rep));
	mutex_unlock(&sess->lock);

	if (ret)
		return ret;
	if (rep.result)
		return -EIO;
	return 0;
}

static int teegris_shm_register_dyn(struct tee_context *ctx,
				    struct tee_shm *shm,
				    struct page **pages,
				    size_t num_pages,
				    unsigned long start __always_unused)
{
	struct teegris_ctx *tctx = ctx ? ctx->data : NULL;
	struct teegris_shm_wait *wait;
	void *kaddr;
	void *vmap_addr = NULL;
	size_t reg_size;
	int id, ret;

	if (!tctx || !shm->size)
		return -EINVAL;

	kaddr = shm->kaddr;
	reg_size = PAGE_ALIGN(shm->size);
	if (!kaddr) {
		if (!pages || !num_pages)
			return -EINVAL;
		vmap_addr = vmap(pages, num_pages, VM_MAP, PAGE_KERNEL);
		if (!vmap_addr)
			return -ENOMEM;
		kaddr = vmap_addr;
		reg_size = num_pages << PAGE_SHIFT;
	}

	ret = teegris_ensure_ctx(tctx);
	if (ret) {
		if (vmap_addr)
			vunmap(vmap_addr);
		return ret;
	}

	wait = kzalloc_obj(*wait);
	if (!wait) {
		if (vmap_addr)
			vunmap(vmap_addr);
		return -ENOMEM;
	}

	init_completion(&wait->released);
	wait->vmap_addr = vmap_addr;

	id = tzdev_mem_register(kaddr, reg_size, 1,
				teegris_shm_release_cb, wait);
	if (id < 0) {
		if (vmap_addr)
			vunmap(vmap_addr);
		kfree(wait);
		return id;
	}

	wait->id = (u32)id;
	ret = xa_insert(&teegris_shm_waits, wait->id, wait, GFP_KERNEL);
	if (ret) {
		(void)teegris_release_mem(wait->id, wait);
		if (wait->vmap_addr)
			vunmap(wait->vmap_addr);
		kfree(wait);
		return ret;
	}

	ret = teegris_grant_shm_rights(tctx, wait->id, (u32)shm->size);
	if (ret) {
		xa_erase(&teegris_shm_waits, wait->id);
		(void)teegris_release_mem(wait->id, wait);
		if (wait->vmap_addr)
			vunmap(wait->vmap_addr);
		kfree(wait);
		return ret;
	}

	shm->sec_world_id = wait->id;
	return 0;
}

static int teegris_shm_unregister_dyn(struct tee_context *ctx __always_unused,
				      struct tee_shm *shm)
{
	struct teegris_shm_wait *wait;
	u32 id = lower_32_bits(shm->sec_world_id);
	int ret;

	if (!id)
		return 0;

	wait = xa_erase(&teegris_shm_waits, id);
	ret = teegris_release_mem(id, wait);
	if (wait && wait->vmap_addr)
		vunmap(wait->vmap_addr);
	kfree(wait);
	shm->sec_world_id = 0;
	return ret;
}

static int teegris_pool_alloc(struct tee_shm_pool *pool __always_unused,
			      struct tee_shm *shm, size_t size, size_t align)
{
	return tee_dyn_shm_alloc_helper(shm, size, align,
					teegris_shm_register_dyn);
}

static void teegris_pool_free(struct tee_shm_pool *pool __always_unused,
			      struct tee_shm *shm)
{
	tee_dyn_shm_free_helper(shm, teegris_shm_unregister_dyn);
}

static void teegris_pool_destroy(struct tee_shm_pool *pool)
{
	kfree(pool);
}

static const struct tee_shm_pool_ops teegris_pool_ops = {
	.alloc = teegris_pool_alloc,
	.free = teegris_pool_free,
	.destroy_pool = teegris_pool_destroy,
};

static const struct tee_driver_ops teegris_ops = {
	.get_version = teegris_get_version,
	.open = teegris_open,
	.close_context = teegris_close_context,
	.release = teegris_release,
	.open_session = teegris_open_session,
	.close_session = teegris_close_session,
	.invoke_func = teegris_invoke_func,
	.cancel_req = teegris_cancel_req,
	.shm_register = teegris_shm_register_dyn,
	.shm_unregister = teegris_shm_unregister_dyn,
};

static const struct tee_desc teegris_desc = {
	.name = "teegris-clnt",
	.ops = &teegris_ops,
	.owner = THIS_MODULE,
};

static const struct tee_driver_ops teegris_supp_ops = {
	.get_version = teegris_get_version,
	.open = teegris_supp_open,
	.release = teegris_supp_release,
	.supp_recv = teegris_supp_recv,
	.supp_send = teegris_supp_send,
};

static const struct tee_desc teegris_supp_desc = {
	.name = "teegris-supp",
	.ops = &teegris_supp_ops,
	.owner = THIS_MODULE,
	.flags = TEE_DESC_PRIVILEGED,
};

static int __init teegris_init(void)
{
	struct tee_shm_pool *pool;
	struct tee_shm_pool *supp_pool;
	int ret;

	mutex_init(&teegris_supp.mutex);
	init_completion(&teegris_supp.req_added);
	INIT_LIST_HEAD(&teegris_supp.reqs);

	ret = teegris_transport_init();
	if (ret)
		return ret;

	pool = kzalloc_obj(*pool);
	if (!pool)
		return -ENOMEM;
	pool->ops = &teegris_pool_ops;

	teegris_teedev = tee_device_alloc(&teegris_desc, NULL, pool, NULL);
	if (IS_ERR(teegris_teedev)) {
		ret = PTR_ERR(teegris_teedev);
		teegris_teedev = NULL;
		kfree(pool);
		return ret;
	}

	ret = tee_device_register(teegris_teedev);
	if (ret) {
		tee_device_unregister(teegris_teedev);
		teegris_teedev = NULL;
		return ret;
	}

	supp_pool = kzalloc_obj(*supp_pool);
	if (!supp_pool) {
		tee_device_unregister(teegris_teedev);
		teegris_teedev = NULL;
		return -ENOMEM;
	}
	supp_pool->ops = &teegris_pool_ops;

	teegris_supp_teedev = tee_device_alloc(&teegris_supp_desc, NULL,
					       supp_pool, NULL);
	if (IS_ERR(teegris_supp_teedev)) {
		ret = PTR_ERR(teegris_supp_teedev);
		teegris_supp_teedev = NULL;
		kfree(supp_pool);
		tee_device_unregister(teegris_teedev);
		teegris_teedev = NULL;
		return ret;
	}

	ret = tee_device_register(teegris_supp_teedev);
	if (ret) {
		tee_device_unregister(teegris_supp_teedev);
		teegris_supp_teedev = NULL;
		tee_device_unregister(teegris_teedev);
		teegris_teedev = NULL;
		return ret;
	}

	pr_info("registered TEEgris TEE devices (%s, %s)\n",
		dev_name(&teegris_teedev->dev),
		dev_name(&teegris_supp_teedev->dev));
	return 0;
}

static void __exit teegris_exit(void)
{
	if (teegris_supp_teedev) {
		tee_device_unregister(teegris_supp_teedev);
		teegris_supp_teedev = NULL;
	}
	if (teegris_teedev) {
		tee_device_unregister(teegris_teedev);
		teegris_teedev = NULL;
	}
	xa_destroy(&teegris_shm_waits);
}

module_init(teegris_init);
module_exit(teegris_exit);

MODULE_AUTHOR("phh");
MODULE_DESCRIPTION("Samsung TEEgris TEE subsystem driver");
MODULE_LICENSE("GPL");
