// SPDX-License-Identifier: GPL-2.0-only
/*
 * Out-of-tree Qualcomm QSEECom TEE driver for gki_world.
 *
 * Exposes the QSEECom transport through the mainline Linux TEE subsystem as
 * /dev/tee0.  Userspace opens a session with UUID QSEECOM-TEE-0001:
 *   open_session: load/start a legacy QSEECom TA image (or look up an
 *                 already-loaded app by name) and bind it to a TEE session.
 *   invoke_func:  send a raw TA command or the DecryptCENC/CopyBuffer
 *                 secure-memory helpers (distinct private function IDs).
 *   supp_recv/supp_send: bridge QSEECom listener callbacks (SFS/RPMB/GPFS)
 *                 to a userspace supplicant through TEE_IOC_SUPPL_*.
 *
 * The actual TZ transport is provided by the in-kernel qcom_scm QSEECom
 * helpers.  The FPC1020 platform driver supplies the QUP clock hooks used
 * around TA calls.
 */

#include <linux/completion.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/gfp.h>
#include <linux/platform_device.h>
#include <linux/tee_core.h>
#include <linux/tee_drv.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#if IS_ENABLED(CONFIG_INPUT_FPC1020_TEE)
int fpc1020_tee_clk_enable(void);
void fpc1020_tee_clk_disable(void);
#else
static inline int fpc1020_tee_clk_enable(void)
{
	return 0;
}

static inline void fpc1020_tee_clk_disable(void)
{
}
#endif

#define QSEECOM_MAX_IMG_SIZE	(8 * 1024 * 1024)
#define QSEECOM_MAX_MSG_SIZE	(256 * 1024)
#define QSEECOM_LST_BUF_SIZE	0x7e000
#define QSEECOM_LST_FS		0x000a
#define QSEECOM_LST_FS_SB	0x5000
#define QSEECOM_LST_RPMB	0x2000
#define QSEECOM_LST_RPMB_SB	0x7000
#define QSEECOM_LST_GPFS	0x7000
#define QSEECOM_LST_GPFS_SB	0x7e000

/* Private TEE function IDs for legacy QSEECom helper commands. */
#define QSEECOM_TZ_FUNC_DEC_CENC	0xffff0001u
#define QSEECOM_TZ_FUNC_COPY_BUF	0xffff0002u
#define QSEECOM_TZ_FUNC_SEND_SHM	0xffff0003u
#define QSEECOM_TZ_FUNC_SEND_SHM_WL	0xffff0004u
#define QSEECOM_TZ_FUNC_GET_VERSION	0xffff0005u

struct qseecom_shm_args {
	__u32 app_id;
	__u32 shm_len;
	__u64 shm_ptr;
	__u32 req_len;
	__u32 rsp_len;
	__u64 rsp_ptr;
};

struct qseecom_shm_wl_args {
	__u32 app_id;
	__u32 shm_len;
	__u64 shm_ptr;
	__u32 req_len;
	__u32 rsp_len;
	__u64 rsp_ptr;
	__u64 sglist_ptr;
	__u32 sglist_len;
	__u32 _pad;
};

struct qseecom_session {
	u32 app_id;
};

struct qseecom_ctx {
	struct xarray sessions;
	u32 next_session;
};

struct qseecom_dev {
	struct device *dev;
	struct tee_device *teedev;
	struct tee_device *supp_teedev;
	struct mutex listener_lock;
	struct mutex supp_lock;
	struct completion supp_ready;
	void *supp_req;
};

struct qseecom_supp_req {
	u32 id;
	u32 len;
	s32 status;
	u8 data[QSEECOM_LST_BUF_SIZE];
	struct completion done;
};

static int qseecom_lst_cb(u32 id, void *buf, size_t len, void *ctx)
{
	struct qseecom_dev *qsee = ctx;
	struct qseecom_supp_req *req;
	size_t n = min_t(size_t, len, QSEECOM_LST_BUF_SIZE);
	long t;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -1;
	req->id = id;
	req->len = n;
	memcpy(req->data, buf, n);
	init_completion(&req->done);

	mutex_lock(&qsee->listener_lock);
	mutex_lock(&qsee->supp_lock);
	qsee->supp_req = req;
	mutex_unlock(&qsee->supp_lock);
	complete(&qsee->supp_ready);

	t = wait_for_completion_interruptible_timeout(&req->done,
						      msecs_to_jiffies(5000));
	if (t > 0) {
		memcpy(buf, req->data, n);
		t = req->status;
	} else {
		pr_warn("qseecom: listener id=0x%x timed out\n", id);
		t = -1;
	}
	mutex_lock(&qsee->supp_lock);
	qsee->supp_req = NULL;
	mutex_unlock(&qsee->supp_lock);
	mutex_unlock(&qsee->listener_lock);
	kfree(req);
	return (int)t;
}

static long qseecom_tz_cmd(struct qseecom_dev *qsee, u32 app_id, u32 func,
			   void __user *uarg)
{
	switch (func) {
	case QSEECOM_TZ_FUNC_DEC_CENC: {
		struct qcom_scm_dec_cenc_tzmem req, out_req;
		struct dma_buf *dbuf = NULL;
		struct dma_buf_attachment *attach = NULL;
		struct sg_table *sgt = NULL;
		u64 u_in, u_out, u_cmd;
		u8 *in_buf = NULL, *out_buf = NULL, *cmd_buf = NULL;
		gfp_t out_gfp = GFP_KERNEL;
		bool out_dmabuf;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		req.app_id = app_id;
		out_dmabuf = req.assign_flags & QCOM_SCM_DEC_CENC_OUT_DMABUF;
		if (!req.entry_count || req.entry_count > QCOM_SCM_DEC_CENC_MAX_ENTRIES ||
		    !req.input_len || !req.output_len ||
		    req.input_len > 0x400000 || req.output_len > 0x400000 ||
		    req.kid_len > 16 || !req.input_ptr ||
		    (!out_dmabuf && !req.output_ptr))
			return -EINVAL;
		if (out_dmabuf && (req.out_type != 1 || req.out_fd < 0))
			return -EINVAL;

		u_in = req.input_ptr;
		u_out = req.output_ptr;
		u_cmd = req.cmd_ptr;
		out_req = req;

		in_buf = alloc_pages_exact(req.input_len, GFP_KERNEL | GFP_DMA);
		if (!in_buf)
			return -ENOMEM;
		if (out_dmabuf) {
			struct scatterlist *sg;
			phys_addr_t out_phys;

			dbuf = dma_buf_get(req.out_fd);
			if (IS_ERR(dbuf)) {
				ret = PTR_ERR(dbuf);
				dev_dbg(qsee->dev, "dec_cenc dmabuf get fd=%d ret=%d\n",
					 req.out_fd, ret);
				dbuf = NULL;
				goto out_tz_free;
			}
			if (dbuf->size < req.output_len) {
				ret = -EINVAL;
				dev_dbg(qsee->dev, "dec_cenc dmabuf size=%zu < %u\n",
					 dbuf->size, req.output_len);
				goto out_tz_free;
			}
			attach = dma_buf_attach(dbuf, qsee->dev);
			if (IS_ERR(attach)) {
				ret = PTR_ERR(attach);
				dev_dbg(qsee->dev, "dec_cenc dmabuf attach ret=%d\n", ret);
				attach = NULL;
				goto out_tz_free;
			}
			sgt = dma_buf_map_attachment_unlocked(attach,
							      DMA_FROM_DEVICE);
			if (IS_ERR(sgt)) {
				ret = PTR_ERR(sgt);
				dev_dbg(qsee->dev, "dec_cenc dmabuf map ret=%d\n", ret);
				sgt = NULL;
				goto out_tz_free;
			}
			sg = sgt->sgl;
			out_phys = sg_phys(sg);
			dev_dbg(qsee->dev, "dec_cenc dmabuf fd=%d size=%zu len=%u nents=%u orig=%u sg0=%pa/%u\n",
				 req.out_fd, dbuf->size, req.output_len, sgt->nents,
				 sgt->orig_nents, &out_phys, sg->length);
			/*
			 * For now use the first contiguous segment; the TA's type-1
			 * registration path validates offset 0 + output_len against
			 * that segment.  (Frames larger than the first segment will
			 * need the full SG array passed through.)
			 */
			if (sgt->nents < 1 || sg->length < req.output_len ||
			    out_phys + req.output_len > 0x100000000ULL) {
				ret = -EINVAL;
				goto out_tz_free;
			}
			/* Use the direct-map address only as a phys token; qcom_scm
			 * avoids all CPU cache/debug accesses with OUT_DMABUF set. */
			req.output_ptr = (u64)(uintptr_t)phys_to_virt(out_phys);
		} else {
			/* alloc_pages_exact gives physically-contiguous direct-mapped
			 * pages (virt_to_phys valid, no vmalloc fallback).
			 * assign_flags bit8 requests low (<4GB) memory for STag. */
			if (req.assign_flags & 0x100)
				out_gfp |= GFP_DMA;
			out_buf = alloc_pages_exact(req.output_len, out_gfp);
			if (!out_buf) {
				ret = -ENOMEM;
				goto out_tz_free;
			}
			memset(out_buf, (req.assign_flags & 0x2000) ? 0xaa : 0,
			       req.output_len);
			req.output_ptr = (u64)(uintptr_t)out_buf;
		}
		if (u_cmd) {
			cmd_buf = kvmalloc(0x1ce0, GFP_KERNEL);
			if (!cmd_buf) {
				ret = -ENOMEM;
				goto out_tz_free;
			}
		}
		if (copy_from_user(in_buf, u64_to_user_ptr(u_in),
				   req.input_len)) {
			ret = -EFAULT;
			goto out_tz_free;
		}

		/* repoint the struct at kernel buffers for the SCM call */
		req.input_ptr = (u64)(uintptr_t)in_buf;
		req.cmd_ptr = (u64)(uintptr_t)cmd_buf;

		ret = fpc1020_tee_clk_enable();
		if (ret)
			goto out_tz_free;

		ret = qcom_scm_qseecom_app_send_dec_cenc_tzmem(&req);
		fpc1020_tee_clk_disable();

		out_req.status = ret ? 0xffffffffu : req.status;
		if (!ret) {
			if (!out_dmabuf) {
				u32 copy_len = min_t(u32, req.input_len,
						     req.output_len);
				if (copy_to_user(u64_to_user_ptr(u_out), out_buf,
						 copy_len))
					ret = -EFAULT;
			}
			if (u_cmd && cmd_buf &&
			    copy_to_user(u64_to_user_ptr(u_cmd), cmd_buf,
					 0x1ce0))
				ret = -EFAULT;
		}
		if (copy_to_user(uarg, &out_req, sizeof(out_req)) && !ret)
			ret = -EFAULT;
out_tz_free:
		if (sgt)
			dma_buf_unmap_attachment_unlocked(attach, sgt,
							  DMA_FROM_DEVICE);
		if (attach)
			dma_buf_detach(dbuf, attach);
		if (dbuf)
			dma_buf_put(dbuf);
		if (cmd_buf)
			kfree(cmd_buf);
		if (in_buf)
			free_pages_exact(in_buf, req.input_len);
		if (out_buf)
			free_pages_exact(out_buf, req.output_len);
		return ret;
	}
	case QSEECOM_TZ_FUNC_COPY_BUF: {
		struct qcom_scm_copy_buf_tzmem req, out_req;
		struct dma_buf *dbuf = NULL;
		struct dma_buf_attachment *attach = NULL;
		struct sg_table *sgt = NULL;
		u64 u_in, u_cmd;
		u8 *in_buf = NULL, *cmd_buf = NULL;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		req.app_id = app_id;
		if (!req.input_len || req.input_len > 0x400000 ||
		    !req.output_len || req.output_len > 0x400000 ||
		    req.offset > req.output_len ||
		    req.input_len > req.output_len - req.offset ||
		    !req.input_ptr ||
		    !(req.flags & QCOM_SCM_COPY_BUF_OUT_DMABUF) ||
		    req.out_fd < 0)
			return -EINVAL;

		u_in = req.input_ptr;
		u_cmd = req.cmd_ptr;
		out_req = req;

		in_buf = alloc_pages_exact(req.input_len, GFP_KERNEL | GFP_DMA);
		if (!in_buf)
			return -ENOMEM;

		dbuf = dma_buf_get(req.out_fd);
		if (IS_ERR(dbuf)) {
			ret = PTR_ERR(dbuf);
			dbuf = NULL;
			goto out_copy_free;
		}
		if (dbuf->size < req.output_len) {
			ret = -EINVAL;
			goto out_copy_free;
		}
		attach = dma_buf_attach(dbuf, qsee->dev);
		if (IS_ERR(attach)) {
			ret = PTR_ERR(attach);
			attach = NULL;
			goto out_copy_free;
		}
		sgt = dma_buf_map_attachment_unlocked(attach, DMA_FROM_DEVICE);
		if (IS_ERR(sgt)) {
			ret = PTR_ERR(sgt);
			sgt = NULL;
			goto out_copy_free;
		}
		{
			struct scatterlist *sg = sgt->sgl;
			phys_addr_t out_phys;

			if (sgt->nents < 1 || sg->length < req.output_len) {
				ret = -EINVAL;
				goto out_copy_free;
			}
			out_phys = sg_phys(sg);
			if (out_phys + req.output_len > 0x100000000ULL) {
				ret = -ERANGE;
				goto out_copy_free;
			}
			/* Direct-map token only; qcom_scm never dereferences or
			 * cache-maintains the CP-owned output buffer. */
			req.output_ptr = (u64)(uintptr_t)phys_to_virt(out_phys);
		}
		if (u_cmd) {
			cmd_buf = kvmalloc(0x1828, GFP_KERNEL);
			if (!cmd_buf) {
				ret = -ENOMEM;
				goto out_copy_free;
			}
		}
		if (copy_from_user(in_buf, u64_to_user_ptr(u_in),
				   req.input_len)) {
			ret = -EFAULT;
			goto out_copy_free;
		}
		req.input_ptr = (u64)(uintptr_t)in_buf;
		req.cmd_ptr = (u64)(uintptr_t)cmd_buf;

		ret = fpc1020_tee_clk_enable();
		if (ret)
			goto out_copy_free;
		ret = qcom_scm_qseecom_app_send_copy_buf_tzmem(&req);
		fpc1020_tee_clk_disable();

		out_req.status = ret ? 0xffffffffu : req.status;
		if (!ret && u_cmd && cmd_buf &&
		    copy_to_user(u64_to_user_ptr(u_cmd), cmd_buf, 0x1828))
			ret = -EFAULT;
		if (copy_to_user(uarg, &out_req, sizeof(out_req)) && !ret)
			ret = -EFAULT;
out_copy_free:
		if (sgt)
			dma_buf_unmap_attachment_unlocked(attach, sgt,
							  DMA_FROM_DEVICE);
		if (attach)
			dma_buf_detach(dbuf, attach);
		if (dbuf)
			dma_buf_put(dbuf);
		if (cmd_buf)
			kfree(cmd_buf);
		if (in_buf)
			free_pages_exact(in_buf, req.input_len);
		return ret;
	}
	case QSEECOM_TZ_FUNC_SEND_SHM: {
		struct qseecom_shm_args req;
		void *shm_buf, *rsp_buf;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		if (!req.shm_len || !req.req_len || !req.rsp_len ||
		    req.shm_len > QSEECOM_MAX_MSG_SIZE ||
		    req.req_len > QSEECOM_MAX_MSG_SIZE ||
		    req.rsp_len > QSEECOM_MAX_MSG_SIZE)
			return -EINVAL;

		shm_buf = kvmalloc(req.shm_len, GFP_KERNEL);
		rsp_buf = kvmalloc(req.rsp_len, GFP_KERNEL);
		if (!shm_buf || !rsp_buf) {
			kvfree(shm_buf);
			kvfree(rsp_buf);
			return -ENOMEM;
		}

		if (copy_from_user(shm_buf, u64_to_user_ptr(req.shm_ptr),
				   req.shm_len)) {
			ret = -EFAULT;
			goto out_shm_free;
		}

		ret = fpc1020_tee_clk_enable();
		if (ret)
			goto out_shm_free;

		ret = qcom_scm_qseecom_app_send_shm_buf(app_id, shm_buf,
							req.shm_len, req.req_len,
							rsp_buf, req.rsp_len);
		fpc1020_tee_clk_disable();
		if (!ret) {
			if (copy_to_user(u64_to_user_ptr(req.shm_ptr), shm_buf,
					 req.shm_len) ||
			    copy_to_user(u64_to_user_ptr(req.rsp_ptr), rsp_buf,
					 req.rsp_len))
				ret = -EFAULT;
		}
out_shm_free:
		kvfree(shm_buf);
		kvfree(rsp_buf);
		return ret;
	}
	case QSEECOM_TZ_FUNC_SEND_SHM_WL: {
		struct qseecom_shm_wl_args req;
		void *shm_buf, *rsp_buf, *sg_buf;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		if (!req.shm_len || !req.req_len || !req.rsp_len ||
		    req.shm_len > QSEECOM_MAX_MSG_SIZE ||
		    req.req_len > QSEECOM_MAX_MSG_SIZE ||
		    req.rsp_len > QSEECOM_MAX_MSG_SIZE ||
		    !req.sglist_ptr || !req.sglist_len ||
		    req.sglist_len > 0x1000)
			return -EINVAL;

		shm_buf = kvmalloc(req.shm_len, GFP_KERNEL);
		rsp_buf = kvmalloc(req.rsp_len, GFP_KERNEL);
		sg_buf = kvmalloc(req.sglist_len, GFP_KERNEL);
		if (!shm_buf || !rsp_buf || !sg_buf) {
			ret = -ENOMEM;
			goto out_wl_free;
		}

		if (copy_from_user(shm_buf, u64_to_user_ptr(req.shm_ptr),
				   req.shm_len) ||
		    copy_from_user(sg_buf, u64_to_user_ptr(req.sglist_ptr),
					   req.sglist_len)) {
			ret = -EFAULT;
			goto out_wl_free;
		}

		ret = fpc1020_tee_clk_enable();
		if (ret)
			goto out_wl_free;

		ret = qcom_scm_qseecom_app_send_shm_wl(app_id, shm_buf,
							req.shm_len, req.req_len,
							rsp_buf, req.rsp_len,
							sg_buf, req.sglist_len);
		fpc1020_tee_clk_disable();
		if (!ret) {
			if (copy_to_user(u64_to_user_ptr(req.shm_ptr), shm_buf,
					 req.shm_len) ||
			    copy_to_user(u64_to_user_ptr(req.rsp_ptr), rsp_buf,
					 req.rsp_len))
				ret = -EFAULT;
		}
out_wl_free:
		kvfree(shm_buf);
		kvfree(rsp_buf);
		kvfree(sg_buf);
		return ret;
	}
	default:
		return -ENOTTY;
	}
}

static void qseecom_tee_get_version(struct tee_device *teedev,
				    struct tee_ioctl_version_data *vers)
{
	vers->impl_id = TEE_IMPL_ID_QTEE;
	vers->impl_caps = 0;
	vers->gen_caps = TEE_GEN_CAP_GP;
}

static int qseecom_tee_open(struct tee_context *ctx)
{
	struct qseecom_ctx *c = kzalloc(sizeof(*c), GFP_KERNEL);

	if (!c)
		return -ENOMEM;
	xa_init_flags(&c->sessions, XA_FLAGS_ALLOC);
	ctx->data = c;
	return 0;
}

static void qseecom_tee_release(struct tee_context *ctx)
{
	struct qseecom_ctx *c = ctx->data;
	struct qseecom_session *sess;
	unsigned long idx;

	if (!c)
		return;
	xa_for_each(&c->sessions, idx, sess)
		kfree(sess);
	xa_destroy(&c->sessions);
	kfree(c);
	ctx->data = NULL;
}

static int qseecom_tee_open_session(struct tee_context *ctx,
				    struct tee_ioctl_open_session_arg *arg,
				    struct tee_param *param)
{
	struct qseecom_dev *qsee = tee_get_drvdata(ctx->teedev);
	struct qseecom_ctx *c = ctx->data;
	struct qseecom_session *sess;
	void *buf;
	u32 app_id = 0;
	u32 mode;
	u32 id;
	int ret;
	static const u8 qsee_uuid[16] = {
		'Q','S','E','E','C','O','M','-','T','E','E','-','0','0','0','1'
	};

	(void)qsee;
	if (memcmp(arg->uuid, qsee_uuid, 16))
		return -ENOENT;
	if (arg->num_params < 3 ||
	    (param[0].attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) !=
		TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT ||
	    (param[1].attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) !=
		TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT ||
	    (param[2].attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) !=
		TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT)
		return -EINVAL;
	if (!param[0].u.ubuf.uaddr || !param[0].u.ubuf.size ||
	    param[0].u.ubuf.size > QSEECOM_MAX_IMG_SIZE + 64)
		return -EINVAL;

	buf = memdup_user(param[0].u.ubuf.uaddr, param[0].u.ubuf.size);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	mode = (u32)param[1].u.value.a;
	if (mode) {
		u64 result = 0, rtype = 0, rdata = 0;

		ret = qcom_scm_qseecom_app_start_buf(buf, mode,
						     param[0].u.ubuf.size,
						     &app_id, &result,
						     &rtype, &rdata);
	} else {
		((char *)buf)[param[0].u.ubuf.size - 1] = '\0';
		ret = qcom_scm_qseecom_app_get_id(buf, &app_id);
	}
	kfree(buf);
	if (ret)
		return ret;

	sess = kzalloc(sizeof(*sess), GFP_KERNEL);
	if (!sess)
		return -ENOMEM;
	sess->app_id = app_id;
	ret = xa_alloc_cyclic(&c->sessions, &id, sess,
			      XA_LIMIT(1, U32_MAX - 1), &c->next_session,
			      GFP_KERNEL);
	if (ret) {
		kfree(sess);
		return ret;
	}
	arg->session = (u32)id;
	arg->ret = 0;
	arg->ret_origin = 0;
	param[2].u.value.a = app_id;
	return 0;
}

static int qseecom_tee_close_session(struct tee_context *ctx, u32 session)
{
	struct qseecom_ctx *c = ctx->data;
	struct qseecom_session *sess;

	if (!c)
		return -EINVAL;
	sess = xa_erase(&c->sessions, session);
	kfree(sess);
	return 0;
}

static int qseecom_tee_invoke(struct tee_context *ctx,
			      struct tee_ioctl_invoke_arg *arg,
			      struct tee_param *param)
{
	struct qseecom_dev *qsee = tee_get_drvdata(ctx->teedev);
	struct qseecom_ctx *c = ctx->data;
	struct qseecom_session *sess;
	void *req_buf = NULL, *rsp_buf = NULL;
	size_t req_len, rsp_len;
	int ret;

	if (arg->func == QSEECOM_TZ_FUNC_GET_VERSION) {
		u32 ver = 0;

		if (!arg->num_params ||
		    (param[0].attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) !=
			TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT)
			return -EINVAL;
		ret = qcom_scm_qseecom_get_version(&ver);
		if (!ret)
			param[0].u.value.a = ver;
		arg->ret = ret ? (u32)ret : 0;
		arg->ret_origin = 0;
		return 0;
	}

	if (arg->func == QSEECOM_TZ_FUNC_DEC_CENC ||
	    arg->func == QSEECOM_TZ_FUNC_COPY_BUF ||
	    arg->func == QSEECOM_TZ_FUNC_SEND_SHM ||
	    arg->func == QSEECOM_TZ_FUNC_SEND_SHM_WL) {
		if (!arg->num_params ||
		    (param[0].attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) !=
			TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INOUT)
			return -EINVAL;
		sess = xa_load(&c->sessions, arg->session);
		if (!sess)
			return -ENOENT;
		ret = qseecom_tz_cmd(qsee, sess->app_id, arg->func,
				     param[0].u.ubuf.uaddr);
		arg->ret = ret ? (u32)ret : 0;
		arg->ret_origin = 0;
		return 0;
	}

	if (!arg->num_params || arg->num_params < 2)
		return -EINVAL;
	if ((param[0].attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) !=
		TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT ||
	    (param[1].attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) !=
		TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT)
		return -EINVAL;

	sess = xa_load(&c->sessions, arg->session);
	if (!sess)
		return -ENOENT;
	req_len = param[0].u.ubuf.size;
	rsp_len = param[1].u.ubuf.size;
	if (!req_len || !rsp_len ||
	    req_len > QSEECOM_MAX_MSG_SIZE || rsp_len > QSEECOM_MAX_MSG_SIZE)
		return -EINVAL;
	req_buf = kvmalloc(req_len, GFP_KERNEL);
	rsp_buf = kvmalloc(rsp_len, GFP_KERNEL);
	if (!req_buf || !rsp_buf) {
		ret = -ENOMEM;
		goto out;
	}
	if (copy_from_user(req_buf, param[0].u.ubuf.uaddr, req_len)) {
		ret = -EFAULT;
		goto out;
	}
	memset(rsp_buf, 0, rsp_len);
	ret = qcom_scm_qseecom_app_send_buf(sess->app_id, req_buf, req_len,
					    rsp_buf, rsp_len);
	if (!ret) {
		if (copy_to_user(param[1].u.ubuf.uaddr, rsp_buf, rsp_len))
			ret = -EFAULT;
		else
			param[1].u.ubuf.size = rsp_len;
	}
	arg->ret = ret ? (u32)ret : 0;
	arg->ret_origin = 0;
out:
	kvfree(req_buf);
	kvfree(rsp_buf);
	return 0;
}

static int qseecom_tee_supp_recv(struct tee_context *ctx, u32 *func,
				 u32 *num_params, struct tee_param *param)
{
	struct qseecom_dev *qsee = tee_get_drvdata(ctx->teedev);
	struct qseecom_supp_req *req;
	int ret;

	if (!*num_params ||
	    (param[0].attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) !=
		TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT ||
	    !param[0].u.ubuf.uaddr)
		return -EINVAL;
	ret = wait_for_completion_interruptible(&qsee->supp_ready);
	if (ret)
		return ret;
	mutex_lock(&qsee->supp_lock);
	req = qsee->supp_req;
	if (!req) {
		mutex_unlock(&qsee->supp_lock);
		return -ENODEV;
	}
	if (param[0].u.ubuf.size < req->len) {
		param[0].u.ubuf.size = req->len;
		mutex_unlock(&qsee->supp_lock);
		return -EINVAL;
	}
	if (copy_to_user(param[0].u.ubuf.uaddr, req->data, req->len)) {
		mutex_unlock(&qsee->supp_lock);
		return -EFAULT;
	}
	param[0].u.ubuf.size = req->len;
	*func = req->id;
	*num_params = 1;
	mutex_unlock(&qsee->supp_lock);
	return 0;
}

static int qseecom_tee_supp_send(struct tee_context *ctx, u32 ret,
				 u32 num_params, struct tee_param *param)
{
	struct qseecom_dev *qsee = tee_get_drvdata(ctx->teedev);
	struct qseecom_supp_req *req;

	if (!num_params ||
	    (param[0].attr & TEE_IOCTL_PARAM_ATTR_TYPE_MASK) !=
		TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT ||
	    !param[0].u.ubuf.uaddr)
		return -EINVAL;
	mutex_lock(&qsee->supp_lock);
	req = qsee->supp_req;
	if (!req) {
		mutex_unlock(&qsee->supp_lock);
		return -EINVAL;
	}
	if (param[0].u.ubuf.size &&
	    copy_from_user(req->data, param[0].u.ubuf.uaddr,
			   min_t(size_t, param[0].u.ubuf.size,
				 sizeof(req->data)))) {
		mutex_unlock(&qsee->supp_lock);
		return -EFAULT;
	}
	req->status = (s32)ret;
	complete(&req->done);
	mutex_unlock(&qsee->supp_lock);
	return 0;
}

static const struct tee_driver_ops qseecom_tee_ops = {
	.get_version = qseecom_tee_get_version,
	.open = qseecom_tee_open,
	.release = qseecom_tee_release,
	.open_session = qseecom_tee_open_session,
	.close_session = qseecom_tee_close_session,
	.invoke_func = qseecom_tee_invoke,
};

static const struct tee_driver_ops qseecom_supp_ops = {
	.get_version = qseecom_tee_get_version,
	.open = qseecom_tee_open,
	.release = qseecom_tee_release,
	.supp_recv = qseecom_tee_supp_recv,
	.supp_send = qseecom_tee_supp_send,
};

static const struct tee_desc qseecom_tee_desc = {
	.name = "qseecom",
	.ops = &qseecom_tee_ops,
	.owner = THIS_MODULE,
};

static const struct tee_desc qseecom_supp_desc = {
	.name = "qseecom-supp",
	.ops = &qseecom_supp_ops,
	.owner = THIS_MODULE,
	.flags = TEE_DESC_PRIVILEGED,
};

static struct qseecom_dev *g_qseecom;
static struct platform_device *g_pdev;

static int __init qseecom_init(void)
{
	struct qseecom_dev *qsee;
	int ret;

	qsee = kzalloc(sizeof(*qsee), GFP_KERNEL);
	if (!qsee)
		return -ENOMEM;
	mutex_init(&qsee->listener_lock);
	mutex_init(&qsee->supp_lock);
	init_completion(&qsee->supp_ready);

	g_pdev = platform_device_register_simple("qseecom-tee", -1, NULL, 0);
	if (IS_ERR(g_pdev)) {
		ret = PTR_ERR(g_pdev);
		g_pdev = NULL;
		goto err_free;
	}
	qsee->dev = &g_pdev->dev;
	qsee->teedev = tee_device_alloc(&qseecom_tee_desc, qsee->dev,
					NULL, qsee);
	if (IS_ERR(qsee->teedev)) {
		ret = PTR_ERR(qsee->teedev);
		qsee->teedev = NULL;
		goto err_put_pdev;
	}
	qsee->supp_teedev = tee_device_alloc(&qseecom_supp_desc, qsee->dev,
					     NULL, qsee);
	if (IS_ERR(qsee->supp_teedev)) {
		ret = PTR_ERR(qsee->supp_teedev);
		qsee->supp_teedev = NULL;
		goto err_unreg_teedev;
	}
	ret = tee_device_register(qsee->teedev);
	if (ret)
		goto err_unreg_supp_teedev;
	ret = tee_device_register(qsee->supp_teedev);
	if (ret)
		goto err_unreg_teedev;

	g_qseecom = qsee;
	qcom_scm_qseecom_set_listener_cb(qseecom_lst_cb, qsee);
	qcom_scm_qseecom_listener_register(QSEECOM_LST_FS,
					   QSEECOM_LST_FS_SB, NULL, NULL, NULL);
	qcom_scm_qseecom_listener_register(QSEECOM_LST_RPMB,
					   QSEECOM_LST_RPMB_SB, NULL, NULL, NULL);
	qcom_scm_qseecom_listener_register(QSEECOM_LST_GPFS,
					   QSEECOM_LST_GPFS_SB, NULL, NULL, NULL);
	pr_info("qseecom: TEE devices %s/%s ready\n",
		qsee->teedev->name, qsee->supp_teedev->name);
	return 0;

err_unreg_supp_teedev:
	tee_device_unregister(qsee->supp_teedev);
err_unreg_teedev:
	tee_device_unregister(qsee->teedev);
err_put_pdev:
	platform_device_unregister(g_pdev);
	g_pdev = NULL;
err_free:
	kfree(qsee);
	return ret;
}

static void __exit qseecom_exit(void)
{
	struct qseecom_dev *qsee = g_qseecom;

	if (qsee) {
		qcom_scm_qseecom_set_listener_cb(NULL, NULL);
		tee_device_unregister(qsee->supp_teedev);
		tee_device_unregister(qsee->teedev);
		kfree(qsee);
		g_qseecom = NULL;
	}
	if (g_pdev) {
		platform_device_unregister(g_pdev);
		g_pdev = NULL;
	}
}

module_init(qseecom_init);
module_exit(qseecom_exit);
MODULE_DESCRIPTION("Qualcomm QSEECom userspace TEE driver (out-of-tree)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
