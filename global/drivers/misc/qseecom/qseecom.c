// SPDX-License-Identifier: GPL-2.0-only
/*
 * Out-of-tree Qualcomm QSEECom userspace chardev for gki_world.
 *
 * Exposes /dev/qseecom over the in-kernel qcom_scm QSEECom transport
 * helpers.  The FPC1020 platform driver provides only the FPC GPIO/IRQ
 * helper and exported QUP AHB clock gate used around TA calls.
 */

#include <linux/completion.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/gfp.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

int fpc1020_tee_clk_enable(void);
void fpc1020_tee_clk_disable(void);

#define QSEECOM_MAX_IMG_SIZE	(8 * 1024 * 1024)
#define QSEECOM_MAX_MSG_SIZE	(256 * 1024)

struct qseecom_ioc_app_id {
	char name[64];
	__u32 app_id;
};

struct qseecom_ioc_app_load {
	__u32 mdt_len;
	__u32 img_len;
	__u64 img_ptr;
	__u32 app_id;
	__u32 _pad;
	__u64 result;
	__u64 resp_type;
	__u64 resp_data;
};

struct qseecom_ioc_app_send {
	__u32 app_id;
	__u32 req_len;
	__u32 rsp_len;
	__u32 _pad;
	__u64 req_ptr;
	__u64 rsp_ptr;
};

struct qseecom_ioc_app_send_shm {
	__u32 app_id;
	__u32 shm_len;
	__u64 shm_ptr;
	__u32 req_len;
	__u32 rsp_len;
	__u64 rsp_ptr;
};

/* OLSON whitelist send: SHM command buffer + a sglistinfo table describing the
 * shared I/O buffers. sglist_ptr points to a userspace array of
 * {__u32 indexAndFlags, __u32 sizeOrCount} entries (SGLISTINFO_TABLE_SIZE bytes). */
struct qseecom_ioc_app_send_shm_wl {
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

struct qseecom_ioc_listener_reg {
	__u32 id;
	__u32 sb_len;
	__u64 result;
	__u64 resp_type;
	__u64 resp_data;
};

struct qseecom_ioc_listener_msg {
	__u32 id;
	__u32 len;
	__s32 status;
	__u32 _pad;
	__u64 buf_ptr;
};

#define QSEECOM_LST_BUF_SIZE	0x7000

#define QSEECOM_IOC_GET_VERSION	_IOR('Q', 1, __u32)
#define QSEECOM_IOC_APP_GET_ID	_IOWR('Q', 2, struct qseecom_ioc_app_id)
#define QSEECOM_IOC_APP_LOAD	_IOWR('Q', 3, struct qseecom_ioc_app_load)
#define QSEECOM_IOC_APP_SEND	_IOWR('Q', 4, struct qseecom_ioc_app_send)
#define QSEECOM_IOC_APP_SEND_SHM _IOWR('Q', 5, struct qseecom_ioc_app_send_shm)
#define QSEECOM_IOC_LISTENER_REG _IOWR('Q', 6, struct qseecom_ioc_listener_reg)
#define QSEECOM_IOC_LISTENER_RECV _IOWR('Q', 7, struct qseecom_ioc_listener_msg)
#define QSEECOM_IOC_LISTENER_RESP _IOW('Q', 8, struct qseecom_ioc_listener_msg)
#define QSEECOM_IOC_APP_SEND_SHM_WL _IOWR('Q', 9, struct qseecom_ioc_app_send_shm_wl)
/* OLSON tzmem DecryptCENC test: command + I/O buffers built in a qcom_tzmem
 * (shmbridge/TZ-accessible) region. Uses the shared qcom_scm_dec_cenc_tzmem struct. */
#define QSEECOM_IOC_APP_SEND_DEC_CENC_TZ _IOWR('Q', 10, struct qcom_scm_dec_cenc_tzmem)
/* OLSON OEMCrypto_CopyBuffer secure output (TA cmd 0x6102a). */
#define QSEECOM_IOC_APP_SEND_COPY_BUF_TZ _IOWR('Q', 11, struct qcom_scm_copy_buf_tzmem)

struct qseecom_dev {
	struct miscdevice misc;
	struct mutex lst_lock;
	struct completion lst_req_ready;
	struct completion lst_rsp_done;
	u32 lst_id;
	u32 lst_len;
	s32 lst_status;
	u8 *lst_buf;
};

static int qseecom_lst_cb(u32 id, void *buf, size_t len, void *ctx)
{
	struct qseecom_dev *qsee = ctx;
	size_t n = min_t(size_t, len, QSEECOM_LST_BUF_SIZE);
	long t;

	if (!qsee->lst_buf)
		return -1;

	mutex_lock(&qsee->lst_lock);
	memcpy(qsee->lst_buf, buf, n);
	qsee->lst_id = id;
	qsee->lst_len = n;
	qsee->lst_status = -1;
	reinit_completion(&qsee->lst_rsp_done);
	complete(&qsee->lst_req_ready);

	t = wait_for_completion_interruptible_timeout(&qsee->lst_rsp_done,
						      msecs_to_jiffies(5000));
	if (t > 0) {
		memcpy(buf, qsee->lst_buf, n);
		t = qsee->lst_status;
	} else {
		pr_warn("qseecom: listener id=0x%x timed out\n", id);
		t = -1;
	}
	mutex_unlock(&qsee->lst_lock);
	return (int)t;
}

static const char *const qsee_probe_apps[] = {
	"qcom.tz.uefisecapp",
	"keymaster",
	"cmnlib",
	"cmnlib64",
	"widevine",
	"fpctzappfingerprint",
	"fingerpr",
	"gptest",
};

static long qseecom_dev_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case QSEECOM_IOC_GET_VERSION: {
		u32 ver = 0;
		int ret = qcom_scm_qseecom_get_version(&ver);

		if (ret)
			return ret;
		return put_user(ver, (__u32 __user *)uarg);
	}
	case QSEECOM_IOC_APP_GET_ID: {
		struct qseecom_ioc_app_id req;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		req.name[sizeof(req.name) - 1] = '\0';
		req.app_id = 0;
		ret = qcom_scm_qseecom_app_get_id(req.name, &req.app_id);
		if (ret)
			return ret;
		return copy_to_user(uarg, &req, sizeof(req)) ? -EFAULT : 0;
	}
	case QSEECOM_IOC_APP_LOAD: {
		struct qseecom_ioc_app_load req;
		void *img;
		u32 app_id = 0;
		u64 result = 0, resp_type = 0, resp_data = 0;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		if (!req.mdt_len || !req.img_len || req.mdt_len > req.img_len ||
		    req.img_len > QSEECOM_MAX_IMG_SIZE)
			return -EINVAL;

		img = vmalloc(req.img_len);
		if (!img)
			return -ENOMEM;

		if (copy_from_user(img, u64_to_user_ptr(req.img_ptr), req.img_len)) {
			vfree(img);
			return -EFAULT;
		}

		ret = qcom_scm_qseecom_app_start_buf(img, req.mdt_len,
						     req.img_len, &app_id,
						     &result, &resp_type,
						     &resp_data);
		vfree(img);

		req.app_id = app_id;
		req.result = result;
		req.resp_type = resp_type;
		req.resp_data = resp_data;
		if (copy_to_user(uarg, &req, sizeof(req)))
			return -EFAULT;
		return ret;
	}
	case QSEECOM_IOC_APP_SEND: {
		struct qseecom_ioc_app_send req;
		void *req_buf, *rsp_buf;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		if (!req.req_len || !req.rsp_len ||
		    req.req_len > QSEECOM_MAX_MSG_SIZE ||
		    req.rsp_len > QSEECOM_MAX_MSG_SIZE)
			return -EINVAL;

		req_buf = kvmalloc(req.req_len, GFP_KERNEL);
		rsp_buf = kvmalloc(req.rsp_len, GFP_KERNEL);
		if (!req_buf || !rsp_buf) {
			kvfree(req_buf);
			kvfree(rsp_buf);
			return -ENOMEM;
		}

		if (copy_from_user(req_buf, u64_to_user_ptr(req.req_ptr),
				   req.req_len)) {
			ret = -EFAULT;
			goto out_free;
		}

		ret = qcom_scm_qseecom_app_send_buf(req.app_id, req_buf,
						    req.req_len, rsp_buf,
						    req.rsp_len);
		if (!ret && copy_to_user(u64_to_user_ptr(req.rsp_ptr), rsp_buf,
					 req.rsp_len))
			ret = -EFAULT;
out_free:
		kvfree(req_buf);
		kvfree(rsp_buf);
		return ret;
	}
	case QSEECOM_IOC_APP_SEND_SHM: {
		struct qseecom_ioc_app_send_shm req;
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

		ret = qcom_scm_qseecom_app_send_shm_buf(req.app_id, shm_buf,
							req.shm_len,
							req.req_len, rsp_buf,
							req.rsp_len);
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
	case QSEECOM_IOC_APP_SEND_SHM_WL: {
		struct qseecom_ioc_app_send_shm_wl req;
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

		ret = qcom_scm_qseecom_app_send_shm_wl(req.app_id, shm_buf,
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
	case QSEECOM_IOC_APP_SEND_DEC_CENC_TZ: {
		struct qseecom_dev *qsee =
			container_of(file->private_data, struct qseecom_dev, misc);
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

		in_buf = alloc_pages_exact(req.input_len, GFP_KERNEL);
		if (!in_buf)
			return -ENOMEM;
		if (out_dmabuf) {
			struct scatterlist *sg;
			phys_addr_t out_phys;

			dbuf = dma_buf_get(req.out_fd);
			if (IS_ERR(dbuf)) {
				ret = PTR_ERR(dbuf);
				dev_dbg(qsee->misc.this_device, "dec_cenc dmabuf get fd=%d ret=%d\n",
					 req.out_fd, ret);
				dbuf = NULL;
				goto out_tz_free;
			}
			if (dbuf->size < req.output_len) {
				ret = -EINVAL;
				dev_dbg(qsee->misc.this_device, "dec_cenc dmabuf size=%zu < %u\n",
					 dbuf->size, req.output_len);
				goto out_tz_free;
			}
			attach = dma_buf_attach(dbuf, qsee->misc.this_device);
			if (IS_ERR(attach)) {
				ret = PTR_ERR(attach);
				dev_dbg(qsee->misc.this_device, "dec_cenc dmabuf attach ret=%d\n", ret);
				attach = NULL;
				goto out_tz_free;
			}
			sgt = dma_buf_map_attachment_unlocked(attach,
							      DMA_FROM_DEVICE);
			if (IS_ERR(sgt)) {
				ret = PTR_ERR(sgt);
				dev_dbg(qsee->misc.this_device, "dec_cenc dmabuf map ret=%d\n", ret);
				sgt = NULL;
				goto out_tz_free;
			}
			sg = sgt->sgl;
			out_phys = sg_phys(sg);
			dev_dbg(qsee->misc.this_device, "dec_cenc dmabuf fd=%d size=%zu len=%u nents=%u orig=%u sg0=%pa/%u\n",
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
	case QSEECOM_IOC_APP_SEND_COPY_BUF_TZ: {
		struct qseecom_dev *qsee =
			container_of(file->private_data, struct qseecom_dev, misc);
		struct qcom_scm_copy_buf_tzmem req, out_req;
		struct dma_buf *dbuf = NULL;
		struct dma_buf_attachment *attach = NULL;
		struct sg_table *sgt = NULL;
		u64 u_in, u_cmd;
		u8 *in_buf = NULL, *cmd_buf = NULL;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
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

		in_buf = alloc_pages_exact(req.input_len, GFP_KERNEL);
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
		attach = dma_buf_attach(dbuf, qsee->misc.this_device);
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
	case QSEECOM_IOC_LISTENER_REG: {
		struct qseecom_ioc_listener_reg req;
		u64 res = 0, type = 0, data = 0;
		int ret;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		ret = qcom_scm_qseecom_listener_register(req.id, req.sb_len,
							 &res, &type, &data);
		req.result = res;
		req.resp_type = type;
		req.resp_data = data;
		if (copy_to_user(uarg, &req, sizeof(req)))
			return -EFAULT;
		return ret;
	}
	case QSEECOM_IOC_LISTENER_RECV: {
		struct qseecom_dev *qsee =
			container_of(file->private_data, struct qseecom_dev, misc);
		struct qseecom_ioc_listener_msg msg;
		size_t n;
		int ret;

		if (copy_from_user(&msg, uarg, sizeof(msg)))
			return -EFAULT;
		ret = wait_for_completion_interruptible(&qsee->lst_req_ready);
		if (ret)
			return ret;
		n = min_t(size_t, msg.len ? msg.len : qsee->lst_len, qsee->lst_len);
		if (copy_to_user(u64_to_user_ptr(msg.buf_ptr), qsee->lst_buf, n))
			return -EFAULT;
		msg.id = qsee->lst_id;
		msg.len = qsee->lst_len;
		if (copy_to_user(uarg, &msg, sizeof(msg)))
			return -EFAULT;
		return 0;
	}
	case QSEECOM_IOC_LISTENER_RESP: {
		struct qseecom_dev *qsee =
			container_of(file->private_data, struct qseecom_dev, misc);
		struct qseecom_ioc_listener_msg msg;
		size_t n;

		if (copy_from_user(&msg, uarg, sizeof(msg)))
			return -EFAULT;
		n = min_t(size_t, msg.len, QSEECOM_LST_BUF_SIZE);
		if (n && copy_from_user(qsee->lst_buf, u64_to_user_ptr(msg.buf_ptr), n))
			return -EFAULT;
		qsee->lst_status = msg.status;
		complete(&qsee->lst_rsp_done);
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations qseecom_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= qseecom_dev_ioctl,
};



static struct qseecom_dev *g_qseecom;

static int __init qseecom_init(void)
{
	struct qseecom_dev *qsee;
	int ret;

	qsee = kzalloc(sizeof(*qsee), GFP_KERNEL);
	if (!qsee)
		return -ENOMEM;

	mutex_init(&qsee->lst_lock);
	init_completion(&qsee->lst_req_ready);
	init_completion(&qsee->lst_rsp_done);
	qsee->lst_buf = kzalloc(QSEECOM_LST_BUF_SIZE, GFP_KERNEL);
	if (!qsee->lst_buf) {
		kfree(qsee);
		return -ENOMEM;
	}

	qsee->misc.minor = MISC_DYNAMIC_MINOR;
	qsee->misc.name = "qseecom";
	qsee->misc.fops = &qseecom_fops;
	ret = misc_register(&qsee->misc);
	if (ret) {
		kfree(qsee->lst_buf);
		kfree(qsee);
		return ret;
	}
	dma_coerce_mask_and_coherent(qsee->misc.this_device,
				     DMA_BIT_MASK(64));

	g_qseecom = qsee;
	qcom_scm_qseecom_set_listener_cb(qseecom_lst_cb, qsee);
	pr_info("qseecom: out-of-tree chardev ready\n");
	return 0;
}

static void __exit qseecom_exit(void)
{
	struct qseecom_dev *qsee = g_qseecom;

	if (!qsee)
		return;
	qcom_scm_qseecom_set_listener_cb(NULL, NULL);
	misc_deregister(&qsee->misc);
	kfree(qsee->lst_buf);
	kfree(qsee);
	g_qseecom = NULL;
}

module_init(qseecom_init);
module_exit(qseecom_exit);
MODULE_DESCRIPTION("Qualcomm QSEECom userspace chardev (out-of-tree)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
