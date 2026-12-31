// SPDX-License-Identifier: GPL-2.0-only
/*
 * Mainline Stateful V4L2 M2M H.264 Video Decoder driver for ST-Ericsson
 * DB8500 SVA MMDSP (via u8500_cm.ko in-kernel NMF API).
 *
 * - OUTPUT:  V4L2_PIX_FMT_H264 (Annex-B Baseline/Main/High Profile up to L4.0)
 * - CAPTURE: V4L2_PIX_FMT_YUV420MB ('ST12', native DB8500 8x16/4x8 macroblock
 *            layout, zero-copy DMABUF exportable directly into u8500-b2r2)
 * - Supports V4L2_EVENT_SOURCE_CHANGE, V4L2_EVENT_EOS, VIDIOC_G_SELECTION
 *   (exact H.264 display crop), V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, and
 *   VIDIOC_DECODER_CMD (STOP drain / START resume).
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "u8500_b2r2_kapi.h"
#include "u8500_cm_kapi.h"
#include "u8500_vdec_h264.h"

#define VDEC_NAME		"u8500-vdec"

#ifndef V4L2_PIX_FMT_YUV420MB
#define V4L2_PIX_FMT_YUV420MB	v4l2_fourcc('S', 'T', '1', '2')
#endif

#define VDEC_MIN_WIDTH		64
#define VDEC_MIN_HEIGHT		64
#define VDEC_MAX_WIDTH		1920
#define VDEC_MAX_HEIGHT		1088
#define VDEC_DEF_WIDTH		320
#define VDEC_DEF_HEIGHT		240

#define VDEC_BS_IN_SIZE		0x00100000U	/* 1.0 MiB single AU Annex-B */
#define VDEC_BS_OUT_SIZE	0x00280000U	/* 2.5 MiB HED CABAC intermediate */
#define VDEC_DEBLOCK_SIZE	0x00040000U	/* 256 KiB deblock line buffer */
#define VDEC_PARAM_SIZE		0x00010000U	/* 64 KiB HAMAC parameter block */
#define VDEC_INT_FALLBACK_SIZE	0x00080000U	/* 512 KiB scratch fallback */
#define VDEC_FRAME_TIMEOUT_MS	500

static char *fw_prefix = "u8500-sva";
module_param(fw_prefix, charp, 0644);
MODULE_PARM_DESC(fw_prefix, "Firmware directory prefix under /lib/firmware (default: u8500-sva)");

static inline u32 swap16(u32 v)
{
	return (v << 16) | (v >> 16);
}

struct u8500_vdec_buf {
	struct v4l2_m2m_buffer m2m;
	struct list_head qnode;
};

struct u8500_vdec_dev {
	struct device *dev;
	struct v4l2_device v4l2_dev;
	struct v4l2_m2m_dev *m2m_dev;
	struct video_device vdev;
	struct mutex dev_mutex;
	struct mutex hw_lock;		/* serializes SVA MMDSP access */
	struct workqueue_struct *wq;
	bool hsem_pushed;
};

struct u8500_vdec_ctx {
	struct v4l2_fh fh;
	struct v4l2_ctrl_handler ctrl_hdl;
	struct v4l2_ctrl *ctrl_min_cap;
	struct u8500_vdec_dev *vdec;
	struct work_struct dec_work;

	spinlock_t q_lock;
	struct list_head out_list;
	struct vb2_v4l2_buffer *queued_cap[VIDEO_MAX_FRAME];
	u32 cap_dma[VIDEO_MAX_FRAME];
	unsigned int num_cap_bufs;

	u32 out_w, out_h, out_sizeimage;
	u32 cap_w, cap_h, cap_sizeimage;
	u32 cap_fmt, cap_bpl, cap_disp_w, cap_disp_h;
	enum v4l2_colorspace colorspace;
	u8 xfer_func, ycbcr_enc, quantization;
	struct v4l2_rect crop;
	u32 out_seq, cap_seq;

	bool header_parsed;
	bool draining;
	bool eos_sent;
	int reorder_depth;
	int min_cap_bufs;
	int last_sps_id;

	/* Heap-allocated H.264 parser state (avoid ARM32 stack pressure) */
	struct u8500_h264_sps *sps_tbl;
	struct u8500_h264_pps *pps_tbl;
	struct u8500_h264_slice *slices;
	struct u8500_h264_nal *nals;
	struct u8500_h264_scratch *scratch;
	struct u8500_h264_dpb dpb;

	/* SVA NMF runtime session */
	bool sva_ready;
	u32 sva_mb_w, sva_mb_h;
	struct u8500_cm_client *cm;
	u32 cm_dom;
	u32 comp_h264, comp_ddep, comp_adap, comp_cab, comp_rm, comp_ost, comp_prf;
	u32 h2m_start;
	struct u8500_cm_kbind *bind_end;
	u32 mem_int2, mem_mv_esram, mem_int0_esram;
	u32 int2_phys, mv_esram_phys, int0_esram_phys;
	struct completion frame_done;
	u32 last_end_status;

	/* Coherent DMA workspace */
	void *bs_in_v;
	dma_addr_t bs_in_d;
	void *bs_out_v;
	dma_addr_t bs_out_d;
	void *deblock_v;
	dma_addr_t deblock_d;
	void *param_v;
	dma_addr_t param_d;
	void *int_fb_v;
	dma_addr_t int_fb_d;
	void *mv_v[U8500_H264_MAX_DPB];
	dma_addr_t mv_d[U8500_H264_MAX_DPB];
	u32 mv_slots;
	u32 mv_stride;

	/* Internal ST12 DPB buffers (used when CAPTURE != ST12 via B2R2) */
	void *dpb_v[U8500_H264_MAX_DPB];
	dma_addr_t dpb_d[U8500_H264_MAX_DPB];
	u32 dpb_slots;
	u32 dpb_stride;
};

static inline bool vdec_uses_b2r2(const struct u8500_vdec_ctx *ctx)
{
	return ctx->cap_fmt != V4L2_PIX_FMT_YUV420MB;
}

static u32 vdec_fmt_bpp(u32 fourcc)
{
	switch (fourcc) {
	case V4L2_PIX_FMT_XBGR32:
		return 32;
	case V4L2_PIX_FMT_UYVY:
	case V4L2_PIX_FMT_RGB565:
		return 16;
	default:
		return 12;
	}
}

static void vdec_recalc_cap_geom(struct u8500_vdec_ctx *ctx)
{
	u32 bpp = vdec_fmt_bpp(ctx->cap_fmt);

	if (vdec_uses_b2r2(ctx)) {
		ctx->cap_disp_w = ctx->crop.width ? (ctx->crop.width & ~1U) : ctx->cap_w;
		ctx->cap_disp_h = ctx->crop.height ? (ctx->crop.height & ~1U) : ctx->cap_h;
		ctx->cap_bpl = (ctx->cap_disp_w * bpp) / 8U;
		ctx->cap_sizeimage = ctx->cap_bpl * ctx->cap_disp_h;
	} else {
		ctx->cap_disp_w = ctx->cap_w;
		ctx->cap_disp_h = ctx->cap_h;
		ctx->cap_bpl = ctx->cap_w;
		ctx->cap_sizeimage = ctx->cap_w * ctx->cap_h * 3U / 2U;
	}
}

static inline struct u8500_vdec_ctx *fh_to_ctx(struct v4l2_fh *fh)
{
	return container_of(fh, struct u8500_vdec_ctx, fh);
}

static inline struct u8500_vdec_buf *vb_to_vdec_buf(struct vb2_v4l2_buffer *vb)
{
	return container_of(vb, struct u8500_vdec_buf, m2m.vb);
}

/* --- SVA NMF firmware & lifecycle management --- */

static int vdec_load_fw(struct u8500_vdec_dev *vdec, const char *rel,
			const struct firmware **fw_out)
{
	char path[160];
	int ret;

	snprintf(path, sizeof(path), "%s/%s", fw_prefix, rel);
	ret = request_firmware(fw_out, path, vdec->dev);
	if (ret)
		dev_err(vdec->dev, "failed to load firmware '%s': %d\n", path, ret);
	return ret;
}

static int vdec_inst_fw(struct u8500_vdec_ctx *ctx, const char *tmpl,
			const char *name, const char *rel, u32 prio, u32 *out)
{
	const struct firmware *fw = NULL;
	int ret;

	ret = vdec_load_fw(ctx->vdec, rel, &fw);
	if (ret)
		return ret;
	ret = u8500_cm_instantiate(ctx->cm, ctx->cm_dom, tmpl, name,
				   fw->data, fw->size, prio, out);
	release_firmware(fw);
	return ret;
}

static int vdec_bind_async_fw(struct u8500_vdec_ctx *ctx, u32 c, const char *ci,
			      u32 s, const char *si, u32 depth, const char *rel)
{
	const struct firmware *fw = NULL;
	int ret;

	ret = vdec_load_fw(ctx->vdec, rel, &fw);
	if (ret)
		return ret;
	ret = u8500_cm_bind_async(ctx->cm, c, ci, s, si, depth, fw->data, fw->size);
	release_firmware(fw);
	return ret;
}

static void vdec_end_codec_cb(void *priv, u32 method_idx,
			      const void *params, size_t size)
{
	struct u8500_vdec_ctx *ctx = priv;

	if (params && size >= sizeof(u32))
		ctx->last_end_status = *(const u32 *)params;
	complete(&ctx->frame_done);
}

static void vdec_sva_teardown(struct u8500_vdec_ctx *ctx)
{
	struct device *dev = ctx->vdec->dev;
	int i;

	if (ctx->sva_ready && ctx->cm && ctx->h2m_start) {
		u8500_cm_push_event(ctx->cm, ctx->h2m_start, NULL, 0, 2);
		msleep(5);
	}
	if (ctx->cm) {
		u32 comps[] = {
			ctx->comp_adap, ctx->comp_ddep, ctx->comp_cab,
			ctx->comp_h264, ctx->comp_rm, ctx->comp_ost, ctx->comp_prf,
		};

		for (i = 0; i < ARRAY_SIZE(comps); i++)
			if (comps[i])
				u8500_cm_stop_component(ctx->cm, comps[i]);

		if (ctx->mem_int0_esram)
			u8500_cm_free_mpc_mem(ctx->mem_int0_esram);
		if (ctx->mem_mv_esram)
			u8500_cm_free_mpc_mem(ctx->mem_mv_esram);
		if (ctx->mem_int2)
			u8500_cm_free_mpc_mem(ctx->mem_int2);
		if (ctx->bind_end)
			u8500_cm_unbind_to_host(ctx->cm, ctx->bind_end);
		if (ctx->h2m_start)
			u8500_cm_unbind_from_host(ctx->h2m_start);

		u8500_cm_client_destroy(ctx->cm);
	}

	ctx->cm = NULL;
	ctx->cm_dom = 0;
	ctx->comp_h264 = ctx->comp_ddep = ctx->comp_adap = 0;
	ctx->comp_cab = ctx->comp_rm = ctx->comp_ost = ctx->comp_prf = 0;
	ctx->h2m_start = 0;
	ctx->bind_end = NULL;
	ctx->mem_int2 = ctx->mem_mv_esram = ctx->mem_int0_esram = 0;
	ctx->int2_phys = ctx->mv_esram_phys = ctx->int0_esram_phys = 0;
	ctx->sva_ready = false;

	for (i = 0; i < (int)ctx->dpb_slots; i++) {
		if (ctx->dpb_v[i]) {
			dma_free_coherent(dev, ctx->dpb_stride, ctx->dpb_v[i], ctx->dpb_d[i]);
			ctx->dpb_v[i] = NULL;
			ctx->dpb_d[i] = 0;
		}
	}
	ctx->dpb_slots = 0;
	for (i = 0; i < (int)ctx->mv_slots; i++) {
		if (ctx->mv_v[i]) {
			dma_free_coherent(dev, ctx->mv_stride, ctx->mv_v[i], ctx->mv_d[i]);
			ctx->mv_v[i] = NULL;
			ctx->mv_d[i] = 0;
		}
	}
	ctx->mv_slots = 0;
	if (ctx->int_fb_v) {
		dma_free_coherent(dev, VDEC_INT_FALLBACK_SIZE, ctx->int_fb_v, ctx->int_fb_d);
		ctx->int_fb_v = NULL;
	}
	if (ctx->param_v) {
		dma_free_coherent(dev, VDEC_PARAM_SIZE, ctx->param_v, ctx->param_d);
		ctx->param_v = NULL;
	}
	if (ctx->deblock_v) {
		dma_free_coherent(dev, VDEC_DEBLOCK_SIZE, ctx->deblock_v, ctx->deblock_d);
		ctx->deblock_v = NULL;
	}
	if (ctx->bs_out_v) {
		dma_free_coherent(dev, VDEC_BS_OUT_SIZE, ctx->bs_out_v, ctx->bs_out_d);
		ctx->bs_out_v = NULL;
	}
	if (ctx->bs_in_v) {
		dma_free_coherent(dev, VDEC_BS_IN_SIZE, ctx->bs_in_v, ctx->bs_in_d);
		ctx->bs_in_v = NULL;
	}
}

static int vdec_sva_init(struct u8500_vdec_ctx *ctx, u32 mb_w, u32 mb_h)
{
	struct u8500_vdec_dev *vdec = ctx->vdec;
	struct device *dev = vdec->dev;
	struct u8500_cm_domain_cfg dcfg = {
		.core_id = U8500_CM_CORE_SVA,
		.esram_code_sz = 0x20000,
		.esram_data_sz = 0x44c00,
		.sdram_code_sz = 0x200000,
		.sdram_data_sz = 0x200000,
	};
	const struct firmware *fw = NULL;
	u32 int2_words, mv_esram_words, dpb_slots;
	void *int2_virt = NULL;
	int ret, i;

	if (ctx->sva_ready && ctx->sva_mb_w == mb_w && ctx->sva_mb_h == mb_h)
		return 0;
	if (ctx->sva_ready)
		vdec_sva_teardown(ctx);

	ctx->bs_in_v = dma_alloc_coherent(dev, VDEC_BS_IN_SIZE, &ctx->bs_in_d, GFP_KERNEL);
	ctx->bs_out_v = dma_alloc_coherent(dev, VDEC_BS_OUT_SIZE, &ctx->bs_out_d, GFP_KERNEL);
	ctx->deblock_v = dma_alloc_coherent(dev, VDEC_DEBLOCK_SIZE, &ctx->deblock_d, GFP_KERNEL);
	ctx->param_v = dma_alloc_coherent(dev, VDEC_PARAM_SIZE, &ctx->param_d, GFP_KERNEL);
	ctx->int_fb_v = dma_alloc_coherent(dev, VDEC_INT_FALLBACK_SIZE, &ctx->int_fb_d, GFP_KERNEL);
	if (!ctx->bs_in_v || !ctx->bs_out_v || !ctx->deblock_v ||
	    !ctx->param_v || !ctx->int_fb_v) {
		ret = -ENOMEM;
		goto err;
	}

	/* Per-DPB-slot CupContext MV buffers: mb_w * mb_h * 192 B (aligned 4 KiB) */
	ctx->mv_stride = ALIGN(mb_w * mb_h * 192U, 4096U);
	if (ctx->mv_stride < 0x10000U)
		ctx->mv_stride = 0x10000U;
	dpb_slots = clamp_t(u32, ctx->min_cap_bufs, 2,
			    vdec_uses_b2r2(ctx) ?
			    ((mb_w * mb_h >= 120U * 68U) ? 6U : 8U) :
			    U8500_H264_MAX_DPB);
	if (!vdec_uses_b2r2(ctx) && ctx->num_cap_bufs)
		dpb_slots = clamp_t(u32, ctx->num_cap_bufs, 2, U8500_H264_MAX_DPB);
	ctx->mv_slots = dpb_slots;
	ctx->dpb.cap = (int)dpb_slots;
	for (i = 0; i < (int)dpb_slots; i++) {
		ctx->mv_v[i] = dma_alloc_coherent(dev, ctx->mv_stride, &ctx->mv_d[i], GFP_KERNEL);
		if (!ctx->mv_v[i]) {
			dev_err(dev, "failed to alloc MV slot %d/%u (%u B)\n",
				i, dpb_slots, ctx->mv_stride);
			ret = -ENOMEM;
			goto err;
		}
		ctx->dpb.slot[i].mv_phys = (u32)ctx->mv_d[i];
	}

	if (vdec_uses_b2r2(ctx)) {
		ctx->dpb_stride = ALIGN(mb_w * 16U * mb_h * 16U * 3U / 2U, 4096U);
		ctx->dpb_slots = dpb_slots;
		for (i = 0; i < (int)dpb_slots; i++) {
			ctx->dpb_v[i] = dma_alloc_coherent(dev, ctx->dpb_stride,
							   &ctx->dpb_d[i], GFP_KERNEL);
			if (!ctx->dpb_v[i]) {
				dev_err(dev, "failed to alloc ST12 DPB slot %d/%u (%u B)\n",
					i, dpb_slots, ctx->dpb_stride);
				ret = -ENOMEM;
				goto err;
			}
		}
	}

	if (!vdec->hsem_pushed) {
		ret = vdec_load_fw(vdec, "hybrid_hsem.elf4nmf", &fw);
		if (ret)
			goto err;
		u8500_cm_push_component("hybrid_hsem", fw->data, fw->size);
		release_firmware(fw);
		fw = NULL;
		vdec->hsem_pushed = true;
	}

	ctx->cm = u8500_cm_client_create();
	if (!ctx->cm) {
		ret = -ENOMEM;
		goto err;
	}

	ret = u8500_cm_create_domain(ctx->cm, &dcfg, &ctx->cm_dom);
	if (ret)
		goto err;

	ret = vdec_inst_fw(ctx, "h264dec.mpc.h264dec", "cH264dec",
			   "h264dec/mpc/h264dec.elf4nmf", U8500_CM_PRIO_NORMAL, &ctx->comp_h264);
	if (ret)
		goto err;
	ret = vdec_inst_fw(ctx, "h264dec.mpc.ddep", "cDdep",
			   "h264dec/mpc/ddep.elf4nmf", U8500_CM_PRIO_URGENT, &ctx->comp_ddep);
	if (ret)
		goto err;
	ret = vdec_inst_fw(ctx, "h264dec.mpc.adapter", "cAdapter",
			   "h264dec/mpc/adapter.elf4nmf", U8500_CM_PRIO_URGENT, &ctx->comp_adap);
	if (ret)
		goto err;
	ret = vdec_inst_fw(ctx, "h264dec.mpc.cabac", "cCabac",
			   "h264dec/mpc/cabac.elf4nmf", U8500_CM_PRIO_URGENT, &ctx->comp_cab);
	if (ret)
		goto err;
	ret = vdec_inst_fw(ctx, "resource_manager", "cResource_manager",
			   "resource_manager.elf4nmf", U8500_CM_PRIO_URGENT, &ctx->comp_rm);
	if (ret)
		goto err;
	ret = vdec_inst_fw(ctx, "osttrace.mmdsp", "osttracedsp",
			   "osttrace/mmdsp.elf4nmf", U8500_CM_PRIO_NORMAL, &ctx->comp_ost);
	if (ret)
		goto err;
	ret = vdec_inst_fw(ctx, "debug.mpc.dsp_printf", "dsp_printf",
			   "debug/mpc/dsp_printf.elf4nmf", U8500_CM_PRIO_NORMAL, &ctx->comp_prf);
	if (ret)
		goto err;

	ret = u8500_cm_bind_sync(ctx->cm, ctx->comp_cab,  "osttrace",          ctx->comp_ost,  "osttrace") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_ddep, "osttrace",          ctx->comp_ost,  "osttrace") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_adap, "iStartCodec16bits", ctx->comp_ddep, "iStartCodec") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_ddep, "iEndCodec",         ctx->comp_adap, "iEndCodec16bits") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_cab,  "iMtf",              ctx->comp_rm,   "iMtf") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_cab,  "iInterrupt",        ctx->comp_rm,   "iInterrupt") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_h264, "iBuffer",           ctx->comp_rm,   "iBuffer") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_h264, "iMtf",              ctx->comp_rm,   "iMtf") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_ddep, "oPrintf",           ctx->comp_prf,  "iPrintf") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_cab,  "oPrintf",           ctx->comp_prf,  "iPrintf") ||
	      u8500_cm_bind_sync(ctx->cm, ctx->comp_h264, "oPrintf",           ctx->comp_prf,  "iPrintf");
	if (ret) {
		ret = -EIO;
		goto err;
	}

	ret = vdec_bind_async_fw(ctx, ctx->comp_ddep, "iSendLogEvent", ctx->comp_ddep, "iGetLogEvent", 8,
				 "_ev/h264dec/mpc/ddep/api/log_event.elf4nmf");
	if (ret)
		goto err;
	ret = vdec_bind_async_fw(ctx, ctx->comp_ddep, "iAlgo", ctx->comp_h264, "iAlgo", 8,
				 "_ev/h264dec/mpc/api/algo.elf4nmf");
	if (ret)
		goto err;
	ret = vdec_bind_async_fw(ctx, ctx->comp_ddep, "iResource", ctx->comp_rm, "iResource", 8,
				 "_ev/resource_manager/api/resource.elf4nmf");
	if (ret)
		goto err;
	ret = vdec_bind_async_fw(ctx, ctx->comp_ddep, "iSleep", ctx->comp_rm, "iSleep", 8,
				 "_ev/resource_manager/api/sleep.elf4nmf");
	if (ret)
		goto err;
	ret = vdec_bind_async_fw(ctx, ctx->comp_ddep, "iCabac", ctx->comp_cab, "iCabac", 8,
				 "_ev/h264dec/mpc/api/cabac.elf4nmf");
	if (ret)
		goto err;

	ret = vdec_load_fw(vdec, "_sk/h264dec/mpc/ddep/api/start_codec.elf4nmf", &fw);
	if (ret)
		goto err;
	ret = u8500_cm_bind_from_host(ctx->cm, ctx->comp_adap, "iStartCodec24bits", 8,
				      fw->data, fw->size, &ctx->h2m_start);
	release_firmware(fw);
	fw = NULL;
	if (ret)
		goto err;

	ret = vdec_load_fw(vdec, "_st/h264dec/mpc/ddep/api/end_codec.elf4nmf", &fw);
	if (ret)
		goto err;
	ret = u8500_cm_bind_to_host(ctx->cm, ctx->comp_adap, "iEndCodec24bits", 8,
				    fw->data, fw->size, vdec_end_codec_cb, ctx,
				    &ctx->bind_end);
	release_firmware(fw);
	fw = NULL;
	if (ret)
		goto err;

	u8500_cm_start_component(ctx->cm, ctx->comp_h264);
	u8500_cm_start_component(ctx->cm, ctx->comp_ddep);
	u8500_cm_start_component(ctx->cm, ctx->comp_adap);
	u8500_cm_start_component(ctx->cm, ctx->comp_cab);
	u8500_cm_start_component(ctx->cm, ctx->comp_rm);
	u8500_cm_start_component(ctx->cm, ctx->comp_ost);
	u8500_cm_start_component(ctx->cm, ctx->comp_prf);

	/* Allocate MbSliceMap (SDRAM16) + ESRAM16 line/scratch buffers */
	int2_words = max_t(u32, mb_w * mb_h, 0x012cU);
	ctx->int2_phys = (u32)ctx->int_fb_d;
	if (u8500_cm_alloc_mpc_mem(ctx->cm, ctx->cm_dom, U8500_CM_MEM_SDRAM16,
				   int2_words, 0x3f, &ctx->mem_int2,
				   &ctx->int2_phys, &int2_virt) == 0 && int2_virt)
		memset_io((void __iomem *)int2_virt, 0, int2_words * 2U);

	mv_esram_words = mb_w * 960U;
	u8500_cm_alloc_mpc_mem(ctx->cm, ctx->cm_dom, U8500_CM_MEM_ESRAM16,
			       mv_esram_words, 0x1ff, &ctx->mem_mv_esram,
			       &ctx->mv_esram_phys, NULL);
	u8500_cm_alloc_mpc_mem(ctx->cm, ctx->cm_dom, U8500_CM_MEM_ESRAM16,
			       0x0400, 0x1ff, &ctx->mem_int0_esram,
			       &ctx->int0_esram_phys, NULL);

	/* Send preventSleep (method 4) */
	u8500_cm_push_event(ctx->cm, ctx->h2m_start, NULL, 0, 4);
	usleep_range(5000, 10000);

	ctx->sva_mb_w = mb_w;
	ctx->sva_mb_h = mb_h;
	ctx->sva_ready = true;
	dev_dbg(dev, "SVA H.264 session ready (%ux%u MBs, %u DPB slots, int2=0x%x esram=0x%x/0x%x)\n",
		mb_w, mb_h, dpb_slots, ctx->int2_phys, ctx->mv_esram_phys, ctx->int0_esram_phys);
	return 0;

err:
	vdec_sva_teardown(ctx);
	return ret;
}

/* --- DPB + V4L2 CAPTURE buffer management --- */

static bool vdec_cap_idx_in_dpb(const struct u8500_vdec_ctx *ctx, int cap_idx)
{
	int s;

	for (s = 0; s < ctx->dpb.cap; s++)
		if (ctx->dpb.slot[s].in_use && ctx->dpb.slot[s].cap_idx == cap_idx)
			return true;
	return false;
}

static int vdec_find_free_cap_buf(struct u8500_vdec_ctx *ctx)
{
	unsigned long flags;
	unsigned int i;
	int found = -1;

	spin_lock_irqsave(&ctx->q_lock, flags);
	for (i = 0; i < VIDEO_MAX_FRAME; i++) {
		if (ctx->queued_cap[i] && !vdec_cap_idx_in_dpb(ctx, (int)i)) {
			found = (int)i;
			break;
		}
	}
	spin_unlock_irqrestore(&ctx->q_lock, flags);
	return found;
}

static int vdec_count_pending_output(const struct u8500_vdec_ctx *ctx)
{
	int s, n = 0;

	for (s = 0; s < ctx->dpb.cap; s++)
		if (ctx->dpb.slot[s].in_use && ctx->dpb.slot[s].needs_output)
			n++;
	return n;
}

static bool vdec_emit_slot(struct u8500_vdec_ctx *ctx, int s, bool is_last)
{
	struct u8500_h264_dpb_slot *slot = &ctx->dpb.slot[s];
	struct vb2_v4l2_buffer *vbuf = NULL;
	unsigned long flags;
	int dst_idx;
	bool ok = true;

	if (vdec_uses_b2r2(ctx)) {
		dst_idx = vdec_find_free_cap_buf(ctx);
		if (dst_idx < 0)
			return false;

		spin_lock_irqsave(&ctx->q_lock, flags);
		vbuf = ctx->queued_cap[dst_idx];
		if (vbuf)
			ctx->queued_cap[dst_idx] = NULL;
		spin_unlock_irqrestore(&ctx->q_lock, flags);
		if (!vbuf)
			return false;

		if (u8500_b2r2_convert_st12(slot->fb_phys,
					    ctx->cap_w, ctx->cap_h,
					    ctx->cap_disp_w, ctx->cap_disp_h,
					    ctx->cap_dma[dst_idx],
					    ctx->cap_disp_w, ctx->cap_disp_h,
					    ctx->cap_fmt) != 0) {
			dev_err_ratelimited(ctx->vdec->dev,
					    "B2R2 ST12->%p4cc conversion failed\n",
					    &ctx->cap_fmt);
			ok = false;
		}

		slot->needs_output = false;
		if (!slot->is_ref) {
			slot->in_use = false;
			slot->cap_idx = -1;
		}
	} else {
		if (slot->cap_idx < 0 || slot->cap_idx >= VIDEO_MAX_FRAME) {
			slot->needs_output = false;
			if (!slot->is_ref) {
				slot->in_use = false;
				slot->cap_idx = -1;
			}
			return false;
		}

		spin_lock_irqsave(&ctx->q_lock, flags);
		vbuf = ctx->queued_cap[slot->cap_idx];
		if (vbuf)
			ctx->queued_cap[slot->cap_idx] = NULL;
		spin_unlock_irqrestore(&ctx->q_lock, flags);

		if (!vbuf)
			return false;

		slot->needs_output = false;
		if (!slot->is_ref) {
			slot->in_use = false;
			slot->cap_idx = -1;
		}
	}

	vb2_set_plane_payload(&vbuf->vb2_buf, 0, ctx->cap_sizeimage);
	vbuf->vb2_buf.timestamp = slot->timestamp;
	vbuf->field = V4L2_FIELD_NONE;
	vbuf->sequence = ctx->cap_seq++;
	vbuf->flags = slot->field_flags;
	if (is_last)
		vbuf->flags |= V4L2_BUF_FLAG_LAST;

	vb2_buffer_done(&vbuf->vb2_buf,
			ok ? VB2_BUF_STATE_DONE : VB2_BUF_STATE_ERROR);
	return true;
}

static bool vdec_flush_one_lowest_poc(struct u8500_vdec_ctx *ctx, bool mark_last_if_empty)
{
	int s, best = -1, pending = 0;

	for (s = 0; s < ctx->dpb.cap; s++) {
		if (ctx->dpb.slot[s].in_use && ctx->dpb.slot[s].needs_output) {
			pending++;
			if (best < 0 || ctx->dpb.slot[s].poc < ctx->dpb.slot[best].poc)
				best = s;
		}
	}
	if (best < 0)
		return false;
	return vdec_emit_slot(ctx, best, mark_last_if_empty && (pending == 1));
}

static void vdec_flush_all_output(struct u8500_vdec_ctx *ctx, bool mark_last)
{
	while (vdec_flush_one_lowest_poc(ctx, mark_last))
		;
}

static int vdec_alloc_dpb_slot(struct u8500_vdec_ctx *ctx)
{
	int s, victim;

	for (s = 0; s < ctx->dpb.cap; s++)
		if (!ctx->dpb.slot[s].in_use)
			return s;

	while (vdec_flush_one_lowest_poc(ctx, false)) {
		for (s = 0; s < ctx->dpb.cap; s++)
			if (!ctx->dpb.slot[s].in_use)
				return s;
	}

	victim = 0;
	for (s = 1; s < ctx->dpb.cap; s++)
		if (ctx->dpb.slot[s].poc < ctx->dpb.slot[victim].poc)
			victim = s;
	if (ctx->dpb.slot[victim].needs_output)
		vdec_emit_slot(ctx, victim, false);
	ctx->dpb.slot[victim].in_use = false;
	ctx->dpb.slot[victim].is_ref = 0;
	ctx->dpb.slot[victim].cap_idx = -1;
	return victim;
}

static void vdec_send_eos(struct u8500_vdec_ctx *ctx, bool emitted_last)
{
	static const struct v4l2_event eos_ev = {
		.type = V4L2_EVENT_EOS,
	};

	if (ctx->eos_sent)
		return;

	/* Per V4L2 stateful decoder spec: if no frame carried LAST, emit an empty LAST buffer */
	if (!emitted_last) {
		int free_idx = vdec_find_free_cap_buf(ctx);

		if (free_idx >= 0) {
			struct vb2_v4l2_buffer *vbuf = NULL;
			unsigned long flags;

			spin_lock_irqsave(&ctx->q_lock, flags);
			vbuf = ctx->queued_cap[free_idx];
			if (vbuf)
				ctx->queued_cap[free_idx] = NULL;
			spin_unlock_irqrestore(&ctx->q_lock, flags);

			if (vbuf) {
				vb2_set_plane_payload(&vbuf->vb2_buf, 0, 0);
				vbuf->field = V4L2_FIELD_NONE;
				vbuf->sequence = ctx->cap_seq++;
				vbuf->flags = V4L2_BUF_FLAG_LAST;
				vb2_buffer_done(&vbuf->vb2_buf, VB2_BUF_STATE_DONE);
			}
		}
	}

	ctx->eos_sent = true;
	ctx->draining = false;
	v4l2_event_queue_fh(&ctx->fh, &eos_ev);
}

static void vdec_update_format_from_sps(struct u8500_vdec_ctx *ctx,
					const struct u8500_h264_sps *sps)
{
	u32 mb_w = sps->pic_width_in_mbs;
	u32 mb_h = sps->pic_height_in_map_units * (sps->frame_mbs_only ? 1U : 2U);
	u32 vid_w = clamp_t(u32, mb_w * 16U, VDEC_MIN_WIDTH, VDEC_MAX_WIDTH);
	u32 vid_h = clamp_t(u32, mb_h * 16U, VDEC_MIN_HEIGHT, VDEC_MAX_HEIGHT);
	u32 cu_x = (sps->chroma_format_idc == 1 || sps->chroma_format_idc == 2) ? 2U : 1U;
	u32 cu_y = ((sps->chroma_format_idc == 1) ? 2U : 1U) * (2U - sps->frame_mbs_only);
	u32 cl = sps->crop_left * cu_x;
	u32 cr = sps->crop_right * cu_x;
	u32 ct = sps->crop_top * cu_y;
	u32 cb = sps->crop_bottom * cu_y;
	u32 cw = (vid_w > cl + cr) ? (vid_w - cl - cr) : vid_w;
	u32 ch = (vid_h > ct + cb) ? (vid_h - ct - cb) : vid_h;
	bool changed;
	s32 min_cap;

	if (cw == 0 || ch == 0) {
		cl = ct = 0;
		cw = vid_w;
		ch = vid_h;
	}

	changed = !ctx->header_parsed ||
		  ctx->cap_w != vid_w || ctx->cap_h != vid_h ||
		  ctx->crop.left != (s32)cl || ctx->crop.top != (s32)ct ||
		  ctx->crop.width != cw || ctx->crop.height != ch;

	ctx->cap_w = vid_w;
	ctx->cap_h = vid_h;
	ctx->crop.left = (s32)cl;
	ctx->crop.top = (s32)ct;
	ctx->crop.width = cw;
	ctx->crop.height = ch;
	vdec_recalc_cap_geom(ctx);
	ctx->last_sps_id = sps->sps_id;
	ctx->header_parsed = true;

	/* Reserve enough CAPTURE buffers for max refs + reorder + display */
	min_cap = clamp_t(s32, (s32)sps->max_num_ref_frames + 3, 4, U8500_H264_MAX_DPB);
	if (vid_w * vid_h >= 1920U * 1080U && min_cap > 7)
		min_cap = 7;
	ctx->min_cap_bufs = min_cap;

	if (sps->profile_idc == 66)
		ctx->reorder_depth = 0;
	else
		ctx->reorder_depth = clamp_t(int, (int)sps->max_num_ref_frames + 1, 1, min_cap - 2);

	if (changed) {
		static const struct v4l2_event src_ch = {
			.type = V4L2_EVENT_SOURCE_CHANGE,
			.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION,
		};

		v4l2_event_queue_fh(&ctx->fh, &src_ch);
	}
}

/* --- Hardware SVA frame decode --- */

static int vdec_decode_au(struct u8500_vdec_ctx *ctx,
			  const struct u8500_h264_sps *sps,
			  const struct u8500_h264_pps *pps,
			  int nslices, int cur_slot, int cap_idx,
			  s32 poc, u64 timestamp)
{
	u32 mb_w = sps->pic_width_in_mbs;
	u32 mb_h = sps->pic_height_in_map_units * (sps->frame_mbs_only ? 1U : 2U);
	const struct u8500_h264_slice *sl0 = &ctx->slices[0];
	const struct u8500_h264_slice *sll = &ctx->slices[nslices - 1];
	bool is_idr = (sl0->nal_type == 5);
	bool is_b = (sl0->st5 == 1);
	u32 p_base = (u32)ctx->param_d;
	u8 *p_virt = ctx->param_v;
	u32 bs_phys = (u32)ctx->bs_in_d;
	u8 *bs_virt = ctx->bs_in_v;
	u32 bs_in_start, bs_in_end;
	u32 p_fb_in  = p_base + 0x0000U;
	u32 p_fb_out = p_base + 0x0040U;
	u32 p_int    = p_base + 0x0080U;
	u32 p_bs_in  = p_base + 0x00c0U;
	u32 p_bs_il  = p_base + 0x0100U;
	u32 p_bs_out = p_base + 0x0140U;
	u32 p_bs_ol  = p_base + 0x0180U;
	u32 p_pin    = p_base + 0x0200U;
	u32 p_smat   = p_base + 0x0700U;
	u32 p_pout   = p_base + 0x0a00U;
	u32 p_sl_base  = p_base + 0x1000U;
	u32 p_sbs_base = p_base + 0x3000U;
	u32 p_wt_base  = p_base + 0x4000U;
	u32 *fb_in  = (u32 *)(p_virt + 0x0000U);
	u32 *fb_out = (u32 *)(p_virt + 0x0040U);
	u32 *int_b  = (u32 *)(p_virt + 0x0080U);
	u32 *bs_in  = (u32 *)(p_virt + 0x00c0U);
	u32 *bs_il  = (u32 *)(p_virt + 0x0100U);
	u32 *bs_out = (u32 *)(p_virt + 0x0140U);
	u32 *bs_ol  = (u32 *)(p_virt + 0x0180U);
	u32 *p32    = (u32 *)(p_virt + 0x0200U);
	u16 *p16    = (u16 *)(p_virt + 0x0200U);
	u16 *smat16 = (u16 *)(p_virt + 0x0700U);
	u16 *pout16 = (u16 *)(p_virt + 0x0a00U);
	int dpb_max_idx = cur_slot, first_l0_slot = cur_slot;
	u32 lt_mask = 0;
	bool use_scaling;
	u32 mb_dim, hed_cfg, hed_arg15;
	u32 args[16];
	int s, k, i, j, ret;

	ctx->dpb.slot[cur_slot].in_use = true;
	ctx->dpb.slot[cur_slot].is_ref = (sl0->nal_ref_idc != 0) ? 1 : 0;
	ctx->dpb.slot[cur_slot].needs_output = true;
	ctx->dpb.slot[cur_slot].cap_idx = vdec_uses_b2r2(ctx) ? -1 : cap_idx;
	ctx->dpb.slot[cur_slot].fb_phys = vdec_uses_b2r2(ctx) ?
					  (u32)ctx->dpb_d[cur_slot] :
					  ctx->cap_dma[cap_idx];
	ctx->dpb.slot[cur_slot].frame_num = sl0->frame_num;
	ctx->dpb.slot[cur_slot].frame_num_wrap = sl0->frame_num;
	ctx->dpb.slot[cur_slot].pic_num = sl0->frame_num;
	ctx->dpb.slot[cur_slot].poc = poc;
	ctx->dpb.slot[cur_slot].timestamp = timestamp;
	ctx->dpb.slot[cur_slot].field_flags = is_idr ? V4L2_BUF_FLAG_KEYFRAME :
					      (is_b ? V4L2_BUF_FLAG_BFRAME :
					       V4L2_BUF_FLAG_PFRAME);

	for (s = 0; s < ctx->dpb.cap; s++) {
		if (ctx->dpb.slot[s].in_use) {
			if (s > dpb_max_idx)
				dpb_max_idx = s;
			if (s != cur_slot && ctx->dpb.slot[s].is_ref == 2)
				lt_mask |= BIT(s);
		}
	}

	bs_in_start = bs_phys + (u32)(sl0->nal_off >= 3 ? sl0->nal_off - 3 : sl0->nal_off);
	bs_in_end = bs_phys + (u32)(sll->nal_off + sll->nal_len);

	use_scaling = sps->seq_scaling_matrix_present || pps->pic_scaling_matrix_present;
	if (use_scaling) {
		for (i = 0; i < 6; i++)
			for (j = 0; j < 16; j++)
				smat16[i * 16 + j] = pps->scaling_4x4[i][j];
		for (i = 0; i < 2; i++)
			for (j = 0; j < 64; j++)
				smat16[96 + i * 64 + j] = pps->scaling_8x8[i][j];
	}

	for (k = 0; k < nslices; k++) {
		const struct u8500_h264_slice *sl = &ctx->slices[k];
		u32 sl_off  = 0x1000U + (u32)k * 0x60U;
		u32 sbs_off = 0x3000U + (u32)k * 0x10U;
		u32 wt_off  = 0x4000U + (u32)k * 0x190U;
		u32 *sl32 = (u32 *)(p_virt + sl_off);
		u16 *sl16 = (u16 *)(p_virt + sl_off);
		u32 *sbs  = (u32 *)(p_virt + sbs_off);
		s16 *wt16 = (s16 *)(p_virt + wt_off);
		int ref_l0[16], ref_l1[16];
		u32 nal_phys, cur_phys, end_phys, bs_aligned, bs_bit_off, rem_bytes;

		u8500_h264_build_ref_lists(&ctx->dpb, sps, sl, cur_slot, poc, ref_l0, ref_l1);
		if (k == 0 && sl->st5 != 2 && sl->st5 != 4)
			first_l0_slot = ref_l0[0];

		memset(sl32, 0, 0x60);
		sl16[0x00 / 2] = 0;
		sl16[0x02 / 2] = sl->first_mb_in_slice;
		sl16[0x04 / 2] = sl->slice_type;
		sl16[0x06 / 2] = (u16)k;
		sl16[0x08 / 2] = (sl->st5 == 1) ? sl->direct_spatial : 0;
		sl16[0x0a / 2] = (sl->st5 == 0 || sl->st5 == 1 || sl->st5 == 3)
				 ? sl->num_ref_l0_m1 : 0;
		sl16[0x0c / 2] = (sl->st5 == 1) ? sl->num_ref_l1_m1 : 0;
		sl16[0x0e / 2] = (u16)sl->qp;
		sl16[0x10 / 2] = sl->deblk_idc;
		sl16[0x12 / 2] = (u16)(s16)sl->alpha_c0_div2;
		sl16[0x14 / 2] = (u16)(s16)sl->beta_div2;
		sl16[0x16 / 2] = sl->raw_hdr_bits;

		if (sl->st5 == 0 || sl->st5 == 3) {
			for (i = 0; i < 16; i++)
				sl16[0x18 / 2 + i] = (u16)ref_l0[i];
		} else if (sl->st5 == 1) {
			for (i = 0; i < 16; i++)
				sl16[0x18 / 2 + i] = (u16)(((ref_l1[i] & 0xff) << 8) | (ref_l0[i] & 0xff));
		}

		sl32[0x38 / 4] = swap16(lt_mask);

		if (sl->has_wt) {
			memset(wt16, 0, 0x190);
			wt16[0x00 / 2] = (s16)sl->wt.luma_log2_denom;
			wt16[0x02 / 2] = (s16)sl->wt.chroma_log2_denom;
			for (i = 0; i < 16; i++) {
				wt16[(0x010 + i * 6) / 2 + 0] = sl->wt.luma_w[0][i];
				wt16[(0x010 + i * 6) / 2 + 1] = sl->wt.chroma_w[0][i][0];
				wt16[(0x010 + i * 6) / 2 + 2] = sl->wt.chroma_w[0][i][1];

				wt16[(0x070 + i * 6) / 2 + 0] = sl->wt.luma_o[0][i];
				wt16[(0x070 + i * 6) / 2 + 1] = sl->wt.chroma_o[0][i][0];
				wt16[(0x070 + i * 6) / 2 + 2] = sl->wt.chroma_o[0][i][1];

				wt16[(0x0d0 + i * 6) / 2 + 0] = sl->wt.luma_w[1][i];
				wt16[(0x0d0 + i * 6) / 2 + 1] = sl->wt.chroma_w[1][i][0];
				wt16[(0x0d0 + i * 6) / 2 + 2] = sl->wt.chroma_w[1][i][1];

				wt16[(0x130 + i * 6) / 2 + 0] = sl->wt.luma_o[1][i];
				wt16[(0x130 + i * 6) / 2 + 1] = sl->wt.chroma_o[1][i][0];
				wt16[(0x130 + i * 6) / 2 + 2] = sl->wt.chroma_o[1][i][1];
			}
			sl32[0x3c / 4] = swap16(p_wt_base + (u32)k * 0x190U);
		} else {
			sl32[0x3c / 4] = 0;
		}

		nal_phys = bs_phys + (u32)sl->nal_off;
		cur_phys = nal_phys + (u32)sl->raw_data_byte;
		end_phys = nal_phys + (u32)sl->nal_len;
		if (pps->entropy_coding_mode && sl->raw_data_bit > 0)
			bs_virt[sl->nal_off + sl->raw_data_byte] |= (u8)(0xffU >> sl->raw_data_bit);

		bs_aligned = cur_phys & ~15U;
		bs_bit_off = (cur_phys - bs_aligned) * 8U + sl->raw_data_bit;
		rem_bytes = (end_phys > cur_phys) ? (end_phys - cur_phys) : 0;

		sbs[0] = swap16(cur_phys);
		sbs[1] = swap16(end_phys + 0x800U);
		sbs[2] = sbs[0];
		sbs[3] = sbs[1];

		sl32[0x40 / 4] = swap16((p_sbs_base + (u32)k * 0x10U) | 1U);
		sl32[0x44 / 4] = swap16(bs_aligned);
		sl32[0x48 / 4] = swap16(bs_bit_off);
		sl32[0x4c / 4] = swap16(rem_bytes);
		sl32[0x50 / 4] = (k + 1 < nslices)
				 ? swap16((p_sl_base + (u32)(k + 1) * 0x60U) | 1U)
				 : 0;
	}

	memset(fb_in, 0, 0x40);
	memset(fb_out, 0, 0x40);
	memset(int_b, 0, 0x40);
	fb_in[0]  = swap16(ctx->dpb.slot[first_l0_slot].fb_phys);
	fb_out[0] = swap16(ctx->dpb.slot[cur_slot].fb_phys);
	fb_out[1] = swap16((u32)ctx->deblock_d);
	fb_out[5] = swap16(ctx->mv_esram_phys ? ctx->mv_esram_phys :
			   ((u32)ctx->int_fb_d + 0x40000U));

	int_b[0] = swap16(ctx->int0_esram_phys ? ctx->int0_esram_phys : (u32)ctx->int_fb_d);
	int_b[2] = swap16(ctx->int2_phys);
	int_b[3] = 0x00097e78U;
	int_b[7] = 0x00100800U;

	bs_il[0] = swap16(bs_in_start);
	bs_il[1] = swap16(bs_in_end);
	bs_il[2] = bs_il[0];
	bs_il[3] = bs_il[1];
	bs_in[0] = swap16(p_bs_il | 1U);
	bs_in[1] = 0; bs_in[2] = 0; bs_in[3] = 0;

	bs_ol[0] = swap16((u32)ctx->bs_out_d);
	bs_ol[1] = swap16((u32)ctx->bs_out_d + VDEC_BS_OUT_SIZE - 0x1000U);
	bs_ol[2] = bs_ol[0];
	bs_ol[3] = bs_ol[1];
	bs_out[0] = swap16(p_bs_ol | 1U);
	bs_out[1] = swap16((u32)ctx->bs_out_d + 0xff00U);
	bs_out[2] = 0;
	bs_out[3] = swap16(0x1000U);

	memset(p32, 0, 272);
	p16[0x00 / 2] = sps->log2_max_frame_num;
	p16[0x02 / 2] = sps->poc_type;
	p16[0x04 / 2] = (sps->poc_type == 0) ? sps->log2_max_poc_lsb : 0;
	p16[0x06 / 2] = sps->delta_pic_order_always_zero;
	p16[0x08 / 2] = (u16)mb_w;
	p16[0x0a / 2] = (u16)mb_h;
	p16[0x0c / 2] = sps->frame_mbs_only;
	p16[0x10 / 2] = sps->direct_8x8_inference;
	p16[0x14 / 2] = (u16)dpb_max_idx;
	p16[0x16 / 2] = (u16)cur_slot;
	for (s = 0; s < U8500_H264_MAX_DPB; s++) {
		bool act = (s < ctx->dpb.cap && ctx->dpb.slot[s].in_use);

		p32[(0x18 + s * 4) / 4] = act ? swap16(ctx->dpb.slot[s].fb_phys) : 0;
		p32[(0x5c + s * 4) / 4] = act ? swap16(ctx->dpb.slot[s].mv_phys) : 0;
		p32[(0xa0 + s * 4) / 4] = act ? swap16((u32)ctx->dpb.slot[s].poc) : 0;
	}
	p16[0xe4 / 2] = pps->entropy_coding_mode;
	p16[0xe6 / 2] = pps->bottom_field_pic_order_present;
	p16[0xe8 / 2] = pps->num_ref_idx_l0_default_m1;
	p16[0xea / 2] = pps->num_ref_idx_l1_default_m1;
	p16[0xec / 2] = pps->weighted_pred_flag;
	p16[0xee / 2] = pps->weighted_bipred_idc;
	p16[0xf0 / 2] = (u16)pps->pic_init_qp;
	p16[0xf2 / 2] = (u16)pps->chroma_qp_index_offset;
	p16[0xf4 / 2] = pps->deblk_filter_ctrl_present;
	p16[0xf6 / 2] = pps->constrained_intra_pred;
	p16[0xf8 / 2] = pps->transform_8x8_mode;
	p16[0xfa / 2] = (u16)pps->second_chroma_qp_index_offset;
	p16[0xfc / 2] = 3;
	p16[0xfe / 2] = is_idr ? 1 : (is_b ? 3 : 2);
	p16[0x100 / 2] = (ctx->mv_esram_phys && ctx->int0_esram_phys) ? 3 : 0;
	p32[0x104 / 4] = use_scaling ? swap16(p_smat) : 0;
	p32[0x108 / 4] = swap16(p_sl_base | 1U);

	memset(pout16, 0, 0x40);
	reinit_completion(&ctx->frame_done);
	wmb();

	mb_dim = ((mb_w * mb_h - 1U) << 16) | mb_w;
	hed_cfg =
		((u32)(sps->direct_8x8_inference & 1) << 30) |
		((u32)(pps->transform_8x8_mode & 1) << 27) |
		((u32)(pps->pic_init_qp & 0x3f) << 21) |
		((u32)(pps->num_ref_idx_l1_default_m1 & 0x1f) << 16) |
		((u32)(pps->num_ref_idx_l0_default_m1 & 0x1f) << 11) |
		((u32)(pps->deblk_filter_ctrl_present & 1) << 10) |
		((u32)(pps->weighted_bipred_idc & 1) << 9) |
		((u32)(pps->weighted_pred_flag & 1) << 8) |
		((u32)(sps->delta_pic_order_always_zero & 1) << 6) |
		((u32)(pps->bottom_field_pic_order_present & 1) << 5) |
		((u32)(sps->poc_type & 3) << 3) |
		((u32)(sps->frame_mbs_only & 1) << 2) |
		((u32)(pps->entropy_coding_mode & 1) << 1);
	hed_arg15 =
		(((u32)(sps->poc_type == 0 ? sps->log2_max_poc_lsb : 0)) << 5) |
		((u32)sps->log2_max_frame_num & 0x1fU);

	args[0] = p_fb_in | 1U;
	args[1] = p_fb_out | 1U;
	args[2] = p_int | 1U;
	args[3] = p_bs_in | 1U;
	args[4] = p_bs_out | 1U;
	args[5] = p_pin | 1U;
	args[6] = p_pout | 1U;
	args[7] = 0;
	args[8] = 0;
	args[9] = 0x00000003U;
	args[10] = bs_in_start;
	args[11] = bs_in_end;
	args[12] = (u32)ctx->bs_out_d;
	args[13] = hed_cfg;
	args[14] = mb_dim;
	args[15] = hed_arg15;

	ret = u8500_cm_push_event(ctx->cm, ctx->h2m_start, args, sizeof(args), 0);
	if (ret)
		return ret;

	if (!wait_for_completion_timeout(&ctx->frame_done,
					 msecs_to_jiffies(VDEC_FRAME_TIMEOUT_MS))) {
		dev_err(ctx->vdec->dev, "SVA decode timeout (poc=%d fn=%u slices=%d)\n",
			poc, sl0->frame_num, nslices);
		return -ETIMEDOUT;
	}

	rmb();
	if (pout16[0] != 0)
		dev_dbg(ctx->vdec->dev, "SVA decode err_type=0x%x poc=%d\n",
			pout16[0], poc);
	return 0;
}

/* --- Decode worker --- */

static void vdec_work_fn(struct work_struct *work)
{
	struct u8500_vdec_ctx *ctx = container_of(work, struct u8500_vdec_ctx, dec_work);
	struct u8500_vdec_dev *vdec = ctx->vdec;
	struct vb2_queue *cap_q = v4l2_m2m_get_vq(ctx->fh.m2m_ctx,
						  V4L2_BUF_TYPE_VIDEO_CAPTURE);

	mutex_lock(&vdec->hw_lock);

	for (;;) {
		struct u8500_vdec_buf *obuf = NULL;
		struct vb2_v4l2_buffer *ovb;
		const u8 *src;
		size_t len, i, nnals = 0;
		int nslices = 0, pps_id = -1;
		bool had_hdr = false;
		unsigned long flags;

		spin_lock_irqsave(&ctx->q_lock, flags);
		if (!list_empty(&ctx->out_list))
			obuf = list_first_entry(&ctx->out_list, struct u8500_vdec_buf, qnode);
		spin_unlock_irqrestore(&ctx->q_lock, flags);

		if (!obuf) {
			if (ctx->draining && vb2_is_streaming(cap_q)) {
				bool had_pending = vdec_count_pending_output(ctx) > 0;

				vdec_flush_all_output(ctx, true);
				if (vdec_count_pending_output(ctx) == 0)
					vdec_send_eos(ctx, had_pending);
			}
			break;
		}

		ovb = &obuf->m2m.vb;
		src = vb2_plane_vaddr(&ovb->vb2_buf, 0);
		len = vb2_get_plane_payload(&ovb->vb2_buf, 0);
		if (!src || len < 4) {
			spin_lock_irqsave(&ctx->q_lock, flags);
			list_del_init(&obuf->qnode);
			spin_unlock_irqrestore(&ctx->q_lock, flags);
			vb2_buffer_done(&ovb->vb2_buf, VB2_BUF_STATE_DONE);
			continue;
		}

		/* Scan Annex-B NAL units in this OUTPUT buffer */
		for (i = 0; i + 4 < len && nnals < U8500_H264_MAX_SLICES + 16; i++) {
			if (src[i] == 0 && src[i + 1] == 0 && src[i + 2] == 1) {
				ctx->nals[nnals].off = i + 3;
				ctx->nals[nnals].nal_type = src[i + 3] & 0x1f;
				ctx->nals[nnals].nal_ref_idc = (src[i + 3] >> 5) & 3;
				ctx->nals[nnals].len = 0;
				nnals++;
				i += 2;
			}
		}
		for (i = 0; i < nnals; i++) {
			size_t end = len;

			if (i + 1 < nnals) {
				size_t nx = ctx->nals[i + 1].off - 3;

				while (nx > ctx->nals[i].off && src[nx - 1] == 0)
					nx--;
				end = nx;
			}
			ctx->nals[i].len = end - ctx->nals[i].off;
		}

		/* Parse SPS/PPS NALs first */
		for (i = 0; i < nnals; i++) {
			if (ctx->nals[i].nal_type == 7) {
				struct u8500_h264_sps *tmp = kzalloc(sizeof(*tmp), GFP_KERNEL);

				if (tmp && u8500_h264_parse_sps(src + ctx->nals[i].off,
								ctx->nals[i].len,
								ctx->scratch, tmp) == 0) {
					ctx->sps_tbl[tmp->sps_id] = *tmp;
					vdec_update_format_from_sps(ctx, &ctx->sps_tbl[tmp->sps_id]);
					had_hdr = true;
				}
				kfree(tmp);
			} else if (ctx->nals[i].nal_type == 8) {
				struct u8500_h264_pps *tmp = kzalloc(sizeof(*tmp), GFP_KERNEL);

				if (tmp && u8500_h264_parse_pps(src + ctx->nals[i].off,
								ctx->nals[i].len,
								ctx->sps_tbl,
								ctx->scratch, tmp) == 0) {
					ctx->pps_tbl[tmp->pps_id] = *tmp;
					had_hdr = true;
				}
				kfree(tmp);
			}
		}

		/* Parse VCL slice NALs */
		for (i = 0; i < nnals; i++) {
			if ((ctx->nals[i].nal_type == 1 || ctx->nals[i].nal_type == 5) &&
			    nslices < U8500_H264_MAX_SLICES) {
				if (u8500_h264_parse_slice_hdr(src, &ctx->nals[i],
							       ctx->sps_tbl, ctx->pps_tbl,
							       ctx->scratch,
							       &ctx->slices[nslices]) == 0) {
					if (pps_id < 0)
						pps_id = ctx->slices[nslices].pps_id;
					nslices++;
				}
			}
		}

		/* Header-only buffer (SPS/PPS/SEI/AUD): consume and move on */
		if (nslices == 0) {
			spin_lock_irqsave(&ctx->q_lock, flags);
			list_del_init(&obuf->qnode);
			spin_unlock_irqrestore(&ctx->q_lock, flags);
			ovb->sequence = ctx->out_seq++;
			vb2_buffer_done(&ovb->vb2_buf, VB2_BUF_STATE_DONE);
			continue;
		}

		/* Wait until CAPTURE queue is streaming */
		if (!vb2_is_streaming(cap_q) || !ctx->header_parsed)
			break;

		/* Ensure SVA NMF session is initialized for current coded dimensions */
		{
			const struct u8500_h264_pps *pps = &ctx->pps_tbl[pps_id];
			const struct u8500_h264_sps *sps = &ctx->sps_tbl[pps->sps_id];
			u32 mb_w = sps->pic_width_in_mbs;
			u32 mb_h = sps->pic_height_in_map_units * (sps->frame_mbs_only ? 1U : 2U);
			int cap_idx, cur_slot, eff_reorder, ret;
			s32 poc;

			ret = vdec_sva_init(ctx, mb_w, mb_h);
			if (ret) {
				spin_lock_irqsave(&ctx->q_lock, flags);
				list_del_init(&obuf->qnode);
				spin_unlock_irqrestore(&ctx->q_lock, flags);
				vb2_buffer_done(&ovb->vb2_buf, VB2_BUF_STATE_ERROR);
				continue;
			}

			/* IDR flushes prior POC-ordered pictures and clears old refs */
			if (ctx->slices[0].nal_type == 5) {
				if (!ctx->slices[0].no_output_of_prior_pics)
					vdec_flush_all_output(ctx, false);
				for (i = 0; i < (size_t)ctx->dpb.cap; i++) {
					ctx->dpb.slot[i].in_use = false;
					ctx->dpb.slot[i].is_ref = 0;
					ctx->dpb.slot[i].needs_output = false;
					ctx->dpb.slot[i].cap_idx = -1;
				}
				ctx->dpb.max_lt_idx = -1;
			}

			/* Need a free CAPTURE buffer (in ST12 mode, pinned in DPB) */
			if (vdec_uses_b2r2(ctx)) {
				cap_idx = 0;
				eff_reorder = min_t(int, ctx->reorder_depth,
						    max_t(int, (int)ctx->dpb.cap - 2, 0));
				if (vdec_count_pending_output(ctx) >= eff_reorder &&
				    vdec_find_free_cap_buf(ctx) < 0)
					break;
			} else {
				cap_idx = vdec_find_free_cap_buf(ctx);
				if (cap_idx < 0) {
					/* Emit oldest reordered picture so client can recycle it */
					vdec_flush_one_lowest_poc(ctx, false);
					cap_idx = vdec_find_free_cap_buf(ctx);
					if (cap_idx < 0)
						break;
				}
			}

			/* Pop OUTPUT buffer and copy compressed AU into contiguous bs_in */
			spin_lock_irqsave(&ctx->q_lock, flags);
			list_del_init(&obuf->qnode);
			spin_unlock_irqrestore(&ctx->q_lock, flags);

			if (len + 0x1000U > VDEC_BS_IN_SIZE) {
				dev_err(vdec->dev, "AU size %zu exceeds %u B\n",
					len, VDEC_BS_IN_SIZE);
				vb2_buffer_done(&ovb->vb2_buf, VB2_BUF_STATE_ERROR);
				continue;
			}
			memcpy(ctx->bs_in_v, src, len);
			memset((u8 *)ctx->bs_in_v + len, 0, 64);

			poc = u8500_h264_compute_poc(&ctx->dpb, sps, &ctx->slices[0]);
			u8500_h264_dpb_update_pic_nums(&ctx->dpb, sps, ctx->slices[0].frame_num);
			cur_slot = vdec_alloc_dpb_slot(ctx);

			ret = vdec_decode_au(ctx, sps, pps, nslices, cur_slot, cap_idx,
					     poc, ovb->vb2_buf.timestamp);

			ovb->sequence = ctx->out_seq++;
			vb2_buffer_done(&ovb->vb2_buf,
					ret ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);

			if (ret) {
				ctx->dpb.slot[cur_slot].in_use = false;
				ctx->dpb.slot[cur_slot].is_ref = 0;
				ctx->dpb.slot[cur_slot].needs_output = false;
				ctx->dpb.slot[cur_slot].cap_idx = -1;
				continue;
			}

			u8500_h264_dpb_mark_picture(&ctx->dpb, sps, &ctx->slices[0], cur_slot);

			eff_reorder = min_t(int, ctx->reorder_depth,
					    max_t(int, (int)(vdec_uses_b2r2(ctx) ?
							     ctx->dpb.cap :
							     ctx->num_cap_bufs) - 2, 0));
			while (vdec_count_pending_output(ctx) > eff_reorder)
				if (!vdec_flush_one_lowest_poc(ctx, false))
					break;
		}
	}

	mutex_unlock(&vdec->hw_lock);
}

/* --- vb2 queue operations --- */

static int vdec_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
			    unsigned int *nplanes, unsigned int sizes[],
			    struct device *alloc_devs[])
{
	struct u8500_vdec_ctx *ctx = vb2_get_drv_priv(vq);
	u32 sz;

	if (V4L2_TYPE_IS_OUTPUT(vq->type)) {
		sz = ctx->out_sizeimage;
		if (*nplanes) {
			if (*nplanes != 1 || sizes[0] < sz)
				return -EINVAL;
			return 0;
		}
		if (*nbuffers < 2)
			*nbuffers = 2;
		if (*nbuffers > 8)
			*nbuffers = 8;
	} else {
		u32 mb_w = DIV_ROUND_UP(ctx->cap_w, 16);
		u32 mb_h = DIV_ROUND_UP(ctx->cap_h, 16);
		u32 mv_s = max_t(u32, ALIGN(mb_w * mb_h * 192U, 4096U), 0x10000U);
		u32 st12_s = vdec_uses_b2r2(ctx) ?
			     ALIGN(ctx->cap_w * ctx->cap_h * 3U / 2U, 4096U) : 0;
		u32 avail = 40U * 1024U * 1024U;
		u32 max_pool_bufs, max_bufs;

		if (vdec_uses_b2r2(ctx)) {
			u32 dpb_n = (mb_w * mb_h >= 120U * 68U) ? 6U : 8U;
			u32 dpb_cost = dpb_n * (st12_s + mv_s);

			avail = avail > dpb_cost ? (avail - dpb_cost) : ctx->cap_sizeimage * 2U;
			max_pool_bufs = avail / max_t(u32, ctx->cap_sizeimage, 1U);
		} else {
			max_pool_bufs = (35U * 1024U * 1024U) /
					max_t(u32, ctx->cap_sizeimage + mv_s, 1U);
		}
		max_bufs = clamp_t(u32, max_pool_bufs, 2U, U8500_H264_MAX_DPB);

		sz = ctx->cap_sizeimage;
		if (*nplanes) {
			if (*nplanes != 1 || sizes[0] < sz)
				return -EINVAL;
			return 0;
		}
		if (*nbuffers < 2)
			*nbuffers = 2;
		if (*nbuffers > max_bufs)
			*nbuffers = max_bufs;
		ctx->num_cap_bufs = *nbuffers;
	}

	*nplanes = 1;
	sizes[0] = sz;
	return 0;
}

static int vdec_buf_prepare(struct vb2_buffer *vb)
{
	struct u8500_vdec_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	u32 sz = V4L2_TYPE_IS_OUTPUT(vb->vb2_queue->type) ?
		 ctx->out_sizeimage : ctx->cap_sizeimage;

	if (vb2_plane_size(vb, 0) < sz)
		return -EINVAL;

	if (!V4L2_TYPE_IS_OUTPUT(vb->vb2_queue->type)) {
		vb2_set_plane_payload(vb, 0, sz);
		ctx->cap_dma[vb->index] = (u32)vb2_dma_contig_plane_dma_addr(vb, 0);
	}
	return 0;
}

static void vdec_buf_queue(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct u8500_vdec_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	unsigned long flags;

	spin_lock_irqsave(&ctx->q_lock, flags);
	if (V4L2_TYPE_IS_OUTPUT(vb->vb2_queue->type)) {
		struct u8500_vdec_buf *obuf = vb_to_vdec_buf(vbuf);

		list_add_tail(&obuf->qnode, &ctx->out_list);
	} else {
		ctx->cap_dma[vb->index] = (u32)vb2_dma_contig_plane_dma_addr(vb, 0);
		ctx->queued_cap[vb->index] = vbuf;
	}
	spin_unlock_irqrestore(&ctx->q_lock, flags);

	queue_work(ctx->vdec->wq, &ctx->dec_work);
}

static int vdec_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct u8500_vdec_ctx *ctx = vb2_get_drv_priv(vq);

	if (V4L2_TYPE_IS_OUTPUT(vq->type)) {
		ctx->out_seq = 0;
		ctx->draining = false;
		ctx->eos_sent = false;
	} else {
		ctx->cap_seq = 0;
		ctx->eos_sent = false;
	}
	queue_work(ctx->vdec->wq, &ctx->dec_work);
	return 0;
}

static void vdec_stop_streaming(struct vb2_queue *vq)
{
	struct u8500_vdec_ctx *ctx = vb2_get_drv_priv(vq);
	unsigned long flags;
	unsigned int i;

	cancel_work_sync(&ctx->dec_work);

	if (V4L2_TYPE_IS_OUTPUT(vq->type)) {
		struct u8500_vdec_buf *obuf, *tmp;

		spin_lock_irqsave(&ctx->q_lock, flags);
		list_for_each_entry_safe(obuf, tmp, &ctx->out_list, qnode) {
			list_del_init(&obuf->qnode);
			vb2_buffer_done(&obuf->m2m.vb.vb2_buf, VB2_BUF_STATE_ERROR);
		}
		spin_unlock_irqrestore(&ctx->q_lock, flags);
		ctx->draining = false;
	} else {
		mutex_lock(&ctx->vdec->hw_lock);
		vdec_sva_teardown(ctx);
		for (i = 0; i < U8500_H264_MAX_DPB; i++) {
			ctx->dpb.slot[i].in_use = false;
			ctx->dpb.slot[i].is_ref = 0;
			ctx->dpb.slot[i].needs_output = false;
			ctx->dpb.slot[i].cap_idx = -1;
		}
		ctx->dpb.max_lt_idx = -1;
		ctx->dpb.prev_poc_msb = 0;
		ctx->dpb.prev_poc_lsb = 0;
		ctx->dpb.prev_frame_num = 0;
		ctx->dpb.prev_frame_num_offset = 0;
		mutex_unlock(&ctx->vdec->hw_lock);

		spin_lock_irqsave(&ctx->q_lock, flags);
		for (i = 0; i < VIDEO_MAX_FRAME; i++) {
			if (ctx->queued_cap[i]) {
				vb2_buffer_done(&ctx->queued_cap[i]->vb2_buf,
						VB2_BUF_STATE_ERROR);
				ctx->queued_cap[i] = NULL;
			}
		}
		spin_unlock_irqrestore(&ctx->q_lock, flags);
	}
}

static const struct vb2_ops vdec_vb2_ops = {
	.queue_setup		= vdec_queue_setup,
	.buf_prepare		= vdec_buf_prepare,
	.buf_queue		= vdec_buf_queue,
	.start_streaming	= vdec_start_streaming,
	.stop_streaming		= vdec_stop_streaming,
	.wait_prepare		= vb2_ops_wait_prepare,
	.wait_finish		= vb2_ops_wait_finish,
};

static int vdec_queue_init(void *priv, struct vb2_queue *src_vq,
			   struct vb2_queue *dst_vq)
{
	struct u8500_vdec_ctx *ctx = priv;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->drv_priv = ctx;
	src_vq->buf_struct_size = sizeof(struct u8500_vdec_buf);
	src_vq->ops = &vdec_vb2_ops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &ctx->vdec->dev_mutex;
	src_vq->dev = ctx->vdec->dev;
	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dst_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	dst_vq->drv_priv = ctx;
	dst_vq->buf_struct_size = sizeof(struct u8500_vdec_buf);
	dst_vq->ops = &vdec_vb2_ops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &ctx->vdec->dev_mutex;
	dst_vq->dev = ctx->vdec->dev;
	return vb2_queue_init(dst_vq);
}

/* --- V4L2 ioctls --- */

static int vdec_querycap(struct file *file, void *priv,
			 struct v4l2_capability *cap)
{
	strscpy(cap->driver, VDEC_NAME, sizeof(cap->driver));
	strscpy(cap->card, "DB8500 SVA H.264 Decoder", sizeof(cap->card));
	strscpy(cap->bus_info, "platform:" VDEC_NAME, sizeof(cap->bus_info));
	return 0;
}

static int vdec_enum_fmt_out(struct file *file, void *priv,
			     struct v4l2_fmtdesc *f)
{
	if (f->index != 0)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_H264;
	f->flags = V4L2_FMT_FLAG_COMPRESSED | V4L2_FMT_FLAG_DYN_RESOLUTION;
	strscpy(f->description, "H.264 (Annex-B)", sizeof(f->description));
	return 0;
}

static const u32 vdec_cap_fmts[] = {
	V4L2_PIX_FMT_UYVY,
	V4L2_PIX_FMT_XBGR32,
	V4L2_PIX_FMT_RGB565,
	V4L2_PIX_FMT_YUV420MB,
};

static bool vdec_is_valid_cap_fmt(u32 fourcc)
{
	if (fourcc == V4L2_PIX_FMT_YUV420MB)
		return true;
	if (!u8500_b2r2_available())
		return false;
	return fourcc == V4L2_PIX_FMT_UYVY ||
	       fourcc == V4L2_PIX_FMT_XBGR32 ||
	       fourcc == V4L2_PIX_FMT_RGB565;
}

static int vdec_enum_fmt_cap(struct file *file, void *priv,
			     struct v4l2_fmtdesc *f)
{
	u32 fmt;

	if (!u8500_b2r2_available()) {
		if (f->index != 0)
			return -EINVAL;
		fmt = V4L2_PIX_FMT_YUV420MB;
	} else {
		if (f->index >= ARRAY_SIZE(vdec_cap_fmts))
			return -EINVAL;
		fmt = vdec_cap_fmts[f->index];
	}

	f->pixelformat = fmt;
	switch (fmt) {
	case V4L2_PIX_FMT_UYVY:
		strscpy(f->description, "UYVY 4:2:2 (via B2R2)", sizeof(f->description));
		break;
	case V4L2_PIX_FMT_XBGR32:
		strscpy(f->description, "32-bit XBGR 8-8-8-8 (XR24 via B2R2)", sizeof(f->description));
		break;
	case V4L2_PIX_FMT_RGB565:
		strscpy(f->description, "16-bit RGB 5-6-5 (via B2R2)", sizeof(f->description));
		break;
	default:
		strscpy(f->description, "ST-Ericsson YUV420MB (ST12)", sizeof(f->description));
		break;
	}
	return 0;
}

static int vdec_g_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	struct u8500_vdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));

	f->fmt.pix.width = ctx->out_w;
	f->fmt.pix.height = ctx->out_h;
	f->fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.bytesperline = 0;
	f->fmt.pix.sizeimage = ctx->out_sizeimage;
	f->fmt.pix.colorspace = ctx->colorspace;
	f->fmt.pix.xfer_func = ctx->xfer_func;
	f->fmt.pix.ycbcr_enc = ctx->ycbcr_enc;
	f->fmt.pix.quantization = ctx->quantization;
	return 0;
}

static int vdec_g_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct u8500_vdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));

	f->fmt.pix.width = ctx->cap_disp_w;
	f->fmt.pix.height = ctx->cap_disp_h;
	f->fmt.pix.pixelformat = ctx->cap_fmt;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.bytesperline = ctx->cap_bpl;
	f->fmt.pix.sizeimage = ctx->cap_sizeimage;
	f->fmt.pix.colorspace = ctx->colorspace;
	f->fmt.pix.xfer_func = ctx->xfer_func;
	f->fmt.pix.ycbcr_enc = ctx->ycbcr_enc;
	f->fmt.pix.quantization = ctx->quantization;
	return 0;
}

static int vdec_try_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	u32 w = clamp_t(u32, ALIGN(f->fmt.pix.width ? f->fmt.pix.width : VDEC_DEF_WIDTH, 16),
			VDEC_MIN_WIDTH, VDEC_MAX_WIDTH);
	u32 h = clamp_t(u32, ALIGN(f->fmt.pix.height ? f->fmt.pix.height : VDEC_DEF_HEIGHT, 16),
			VDEC_MIN_HEIGHT, VDEC_MAX_HEIGHT);
	u32 sz = clamp_t(u32, f->fmt.pix.sizeimage ? f->fmt.pix.sizeimage : (w * h),
			 0x20000U, VDEC_BS_IN_SIZE - 0x1000U);

	f->fmt.pix.width = w;
	f->fmt.pix.height = h;
	f->fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.bytesperline = 0;
	f->fmt.pix.sizeimage = sz;
	if (f->fmt.pix.colorspace == V4L2_COLORSPACE_DEFAULT ||
	    f->fmt.pix.colorspace > V4L2_COLORSPACE_DCI_P3)
		f->fmt.pix.colorspace = V4L2_COLORSPACE_REC709;
	return 0;
}

static int vdec_try_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct u8500_vdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	u32 fmt = vdec_is_valid_cap_fmt(f->fmt.pix.pixelformat) ?
		  f->fmt.pix.pixelformat : ctx->cap_fmt;
	u32 bpp = vdec_fmt_bpp(fmt);
	u32 w, h;

	if (fmt != V4L2_PIX_FMT_YUV420MB) {
		w = ctx->header_parsed ? (ctx->crop.width & ~1U) :
			clamp_t(u32, ALIGN(f->fmt.pix.width ? f->fmt.pix.width : ctx->cap_w, 2),
				VDEC_MIN_WIDTH, VDEC_MAX_WIDTH);
		h = ctx->header_parsed ? (ctx->crop.height & ~1U) :
			clamp_t(u32, ALIGN(f->fmt.pix.height ? f->fmt.pix.height : ctx->cap_h, 2),
				VDEC_MIN_HEIGHT, VDEC_MAX_HEIGHT);
		f->fmt.pix.bytesperline = (w * bpp) / 8U;
		f->fmt.pix.sizeimage = f->fmt.pix.bytesperline * h;
	} else {
		w = ctx->header_parsed ? ctx->cap_w :
			clamp_t(u32, ALIGN(f->fmt.pix.width ? f->fmt.pix.width : ctx->cap_w, 16),
				VDEC_MIN_WIDTH, VDEC_MAX_WIDTH);
		h = ctx->header_parsed ? ctx->cap_h :
			clamp_t(u32, ALIGN(f->fmt.pix.height ? f->fmt.pix.height : ctx->cap_h, 16),
				VDEC_MIN_HEIGHT, VDEC_MAX_HEIGHT);
		f->fmt.pix.bytesperline = w;
		f->fmt.pix.sizeimage = w * h * 3U / 2U;
	}

	f->fmt.pix.width = w;
	f->fmt.pix.height = h;
	f->fmt.pix.pixelformat = fmt;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.colorspace = ctx->colorspace;
	f->fmt.pix.xfer_func = ctx->xfer_func;
	f->fmt.pix.ycbcr_enc = ctx->ycbcr_enc;
	f->fmt.pix.quantization = ctx->quantization;
	return 0;
}

static int vdec_s_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	struct u8500_vdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	struct vb2_queue *vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);
	int ret;

	if (vb2_is_busy(vq))
		return -EBUSY;

	ret = vdec_try_fmt_out(file, priv, f);
	if (ret)
		return ret;

	ctx->out_w = f->fmt.pix.width;
	ctx->out_h = f->fmt.pix.height;
	ctx->out_sizeimage = f->fmt.pix.sizeimage;
	ctx->colorspace = f->fmt.pix.colorspace;
	ctx->xfer_func = f->fmt.pix.xfer_func;
	ctx->ycbcr_enc = f->fmt.pix.ycbcr_enc;
	ctx->quantization = f->fmt.pix.quantization;
	if (!ctx->header_parsed) {
		ctx->cap_w = ctx->out_w;
		ctx->cap_h = ctx->out_h;
		ctx->crop.left = 0;
		ctx->crop.top = 0;
		ctx->crop.width = ctx->cap_w;
		ctx->crop.height = ctx->cap_h;
		vdec_recalc_cap_geom(ctx);
	}
	return 0;
}

static int vdec_s_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct u8500_vdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	struct vb2_queue *vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);
	int ret;

	if (vb2_is_busy(vq))
		return -EBUSY;

	ret = vdec_try_fmt_cap(file, priv, f);
	if (ret)
		return ret;

	ctx->cap_fmt = f->fmt.pix.pixelformat;
	if (!ctx->header_parsed) {
		ctx->cap_w = ALIGN(f->fmt.pix.width, 16);
		ctx->cap_h = ALIGN(f->fmt.pix.height, 16);
		ctx->crop.left = 0;
		ctx->crop.top = 0;
		ctx->crop.width = f->fmt.pix.width;
		ctx->crop.height = f->fmt.pix.height;
	}
	vdec_recalc_cap_geom(ctx);
	f->fmt.pix.width = ctx->cap_disp_w;
	f->fmt.pix.height = ctx->cap_disp_h;
	f->fmt.pix.bytesperline = ctx->cap_bpl;
	f->fmt.pix.sizeimage = ctx->cap_sizeimage;
	return 0;
}

static int vdec_g_selection(struct file *file, void *priv,
			    struct v4l2_selection *s)
{
	struct u8500_vdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));

	if (s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	if (vdec_uses_b2r2(ctx)) {
		s->r.left = 0;
		s->r.top = 0;
		s->r.width = ctx->cap_disp_w;
		s->r.height = ctx->cap_disp_h;
		return (s->target == V4L2_SEL_TGT_COMPOSE ||
			s->target == V4L2_SEL_TGT_COMPOSE_DEFAULT ||
			s->target == V4L2_SEL_TGT_COMPOSE_BOUNDS ||
			s->target == V4L2_SEL_TGT_COMPOSE_PADDED) ? 0 : -EINVAL;
	}

	switch (s->target) {
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
		s->r = ctx->crop;
		return 0;
	case V4L2_SEL_TGT_COMPOSE_PADDED:
		s->r.left = 0;
		s->r.top = 0;
		s->r.width = ctx->cap_w;
		s->r.height = ctx->cap_h;
		return 0;
	default:
		return -EINVAL;
	}
}

static int vdec_try_decoder_cmd(struct file *file, void *priv,
				struct v4l2_decoder_cmd *cmd)
{
	switch (cmd->cmd) {
	case V4L2_DEC_CMD_STOP:
		cmd->stop.pts = 0;
		cmd->flags = 0;
		return 0;
	case V4L2_DEC_CMD_START:
		cmd->start.speed = 0;
		cmd->start.format = V4L2_DEC_START_FMT_NONE;
		cmd->flags = 0;
		return 0;
	default:
		return -EINVAL;
	}
}

static int vdec_decoder_cmd(struct file *file, void *priv,
			    struct v4l2_decoder_cmd *cmd)
{
	struct u8500_vdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	int ret = vdec_try_decoder_cmd(file, priv, cmd);

	if (ret)
		return ret;

	if (cmd->cmd == V4L2_DEC_CMD_STOP) {
		ctx->draining = true;
		queue_work(ctx->vdec->wq, &ctx->dec_work);
	} else if (cmd->cmd == V4L2_DEC_CMD_START) {
		ctx->draining = false;
		ctx->eos_sent = false;
		queue_work(ctx->vdec->wq, &ctx->dec_work);
	}
	return 0;
}

static int vdec_subscribe_event(struct v4l2_fh *fh,
				const struct v4l2_event_subscription *sub)
{
	switch (sub->type) {
	case V4L2_EVENT_EOS:
		return v4l2_event_subscribe(fh, sub, 2, NULL);
	case V4L2_EVENT_SOURCE_CHANGE:
		return v4l2_src_change_event_subscribe(fh, sub);
	default:
		return v4l2_ctrl_subscribe_event(fh, sub);
	}
}

static int vdec_enum_framesizes(struct file *file, void *priv,
				struct v4l2_frmsizeenum *fsize)
{
	u32 step;

	if (fsize->index != 0)
		return -EINVAL;
	if (fsize->pixel_format != V4L2_PIX_FMT_H264 &&
	    !vdec_is_valid_cap_fmt(fsize->pixel_format))
		return -EINVAL;

	step = (fsize->pixel_format == V4L2_PIX_FMT_YUV420MB) ? 16 : 2;
	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise.min_width = VDEC_MIN_WIDTH;
	fsize->stepwise.max_width = VDEC_MAX_WIDTH;
	fsize->stepwise.step_width = step;
	fsize->stepwise.min_height = VDEC_MIN_HEIGHT;
	fsize->stepwise.max_height = VDEC_MAX_HEIGHT;
	fsize->stepwise.step_height = step;
	return 0;
}

static const struct v4l2_ioctl_ops vdec_ioctl_ops = {
	.vidioc_querycap		= vdec_querycap,
	.vidioc_enum_fmt_vid_out	= vdec_enum_fmt_out,
	.vidioc_enum_fmt_vid_cap	= vdec_enum_fmt_cap,
	.vidioc_g_fmt_vid_out		= vdec_g_fmt_out,
	.vidioc_g_fmt_vid_cap		= vdec_g_fmt_cap,
	.vidioc_try_fmt_vid_out		= vdec_try_fmt_out,
	.vidioc_try_fmt_vid_cap		= vdec_try_fmt_cap,
	.vidioc_s_fmt_vid_out		= vdec_s_fmt_out,
	.vidioc_s_fmt_vid_cap		= vdec_s_fmt_cap,
	.vidioc_g_selection		= vdec_g_selection,
	.vidioc_enum_framesizes		= vdec_enum_framesizes,
	.vidioc_try_decoder_cmd		= vdec_try_decoder_cmd,
	.vidioc_decoder_cmd		= vdec_decoder_cmd,
	.vidioc_subscribe_event		= vdec_subscribe_event,
	.vidioc_unsubscribe_event	= v4l2_event_unsubscribe,
	.vidioc_reqbufs			= v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf		= v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf			= v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf			= v4l2_m2m_ioctl_dqbuf,
	.vidioc_create_bufs		= v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf			= v4l2_m2m_ioctl_expbuf,
	.vidioc_prepare_buf		= v4l2_m2m_ioctl_prepare_buf,
	.vidioc_streamon		= v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff		= v4l2_m2m_ioctl_streamoff,
};

static void vdec_device_run(void *priv)
{
	/* Decoding is driven asynchronously by ctx->dec_work */
}

static const struct v4l2_m2m_ops vdec_m2m_ops = {
	.device_run = vdec_device_run,
};

static int vdec_g_volatile_ctrl(struct v4l2_ctrl *ctrl)
{
	struct u8500_vdec_ctx *ctx = container_of(ctrl->handler,
						  struct u8500_vdec_ctx, ctrl_hdl);

	if (ctrl->id == V4L2_CID_MIN_BUFFERS_FOR_CAPTURE) {
		ctrl->val = ctx->min_cap_bufs;
		return 0;
	}
	return -EINVAL;
}

static const struct v4l2_ctrl_ops vdec_ctrl_ops = {
	.g_volatile_ctrl = vdec_g_volatile_ctrl,
};

/* --- file operations --- */

static int vdec_open(struct file *file)
{
	struct u8500_vdec_dev *vdec = video_drvdata(file);
	struct u8500_vdec_ctx *ctx;
	int ret, i;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->sps_tbl = kvzalloc(U8500_H264_MAX_SPS * sizeof(*ctx->sps_tbl), GFP_KERNEL);
	ctx->pps_tbl = kvzalloc(U8500_H264_MAX_PPS * sizeof(*ctx->pps_tbl), GFP_KERNEL);
	ctx->slices = kvzalloc(U8500_H264_MAX_SLICES * sizeof(*ctx->slices), GFP_KERNEL);
	ctx->nals = kvzalloc((U8500_H264_MAX_SLICES + 16) * sizeof(*ctx->nals), GFP_KERNEL);
	ctx->scratch = kzalloc(sizeof(*ctx->scratch), GFP_KERNEL);
	if (!ctx->sps_tbl || !ctx->pps_tbl || !ctx->slices || !ctx->nals || !ctx->scratch) {
		ret = -ENOMEM;
		goto err_free;
	}

	ctx->vdec = vdec;
	spin_lock_init(&ctx->q_lock);
	INIT_LIST_HEAD(&ctx->out_list);
	INIT_WORK(&ctx->dec_work, vdec_work_fn);
	init_completion(&ctx->frame_done);

	ctx->out_w = VDEC_DEF_WIDTH;
	ctx->out_h = VDEC_DEF_HEIGHT;
	ctx->out_sizeimage = 0x80000U;
	ctx->cap_w = VDEC_DEF_WIDTH;
	ctx->cap_h = VDEC_DEF_HEIGHT;
	ctx->cap_fmt = u8500_b2r2_available() ? V4L2_PIX_FMT_UYVY :
						V4L2_PIX_FMT_YUV420MB;
	ctx->colorspace = V4L2_COLORSPACE_REC709;
	ctx->xfer_func = V4L2_XFER_FUNC_DEFAULT;
	ctx->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	ctx->quantization = V4L2_QUANTIZATION_DEFAULT;
	ctx->crop.width = ctx->cap_w;
	ctx->crop.height = ctx->cap_h;
	vdec_recalc_cap_geom(ctx);
	ctx->min_cap_bufs = 4;
	ctx->dpb.max_lt_idx = -1;
	for (i = 0; i < U8500_H264_MAX_DPB; i++)
		ctx->dpb.slot[i].cap_idx = -1;

	v4l2_fh_init(&ctx->fh, &vdec->vdev);
	file->private_data = &ctx->fh;

	v4l2_ctrl_handler_init(&ctx->ctrl_hdl, 2);
	ctx->ctrl_min_cap = v4l2_ctrl_new_std(&ctx->ctrl_hdl, &vdec_ctrl_ops,
					      V4L2_CID_MIN_BUFFERS_FOR_CAPTURE,
					      2, U8500_H264_MAX_DPB, 1, 4);
	if (ctx->ctrl_min_cap)
		ctx->ctrl_min_cap->flags |= V4L2_CTRL_FLAG_VOLATILE;
	if (ctx->ctrl_hdl.error) {
		ret = ctx->ctrl_hdl.error;
		goto err_ctrl;
	}
	ctx->fh.ctrl_handler = &ctx->ctrl_hdl;

	mutex_lock(&vdec->dev_mutex);
	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(vdec->m2m_dev, ctx, vdec_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		mutex_unlock(&vdec->dev_mutex);
		goto err_ctrl;
	}
	v4l2_fh_add(&ctx->fh, file);
	mutex_unlock(&vdec->dev_mutex);
	return 0;

err_ctrl:
	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);
	v4l2_fh_exit(&ctx->fh);
err_free:
	kfree(ctx->scratch);
	kvfree(ctx->nals);
	kvfree(ctx->slices);
	kvfree(ctx->pps_tbl);
	kvfree(ctx->sps_tbl);
	kfree(ctx);
	return ret;
}

static int vdec_release(struct file *file)
{
	struct u8500_vdec_dev *vdec = video_drvdata(file);
	struct u8500_vdec_ctx *ctx = fh_to_ctx(file->private_data);

	cancel_work_sync(&ctx->dec_work);

	mutex_lock(&vdec->dev_mutex);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	v4l2_fh_del(&ctx->fh, file);
	v4l2_fh_exit(&ctx->fh);
	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);
	mutex_unlock(&vdec->dev_mutex);

	mutex_lock(&vdec->hw_lock);
	vdec_sva_teardown(ctx);
	mutex_unlock(&vdec->hw_lock);

	kfree(ctx->scratch);
	kvfree(ctx->nals);
	kvfree(ctx->slices);
	kvfree(ctx->pps_tbl);
	kvfree(ctx->sps_tbl);
	kfree(ctx);
	return 0;
}

static const struct v4l2_file_operations vdec_fops = {
	.owner		= THIS_MODULE,
	.open		= vdec_open,
	.release	= vdec_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

/* --- platform driver --- */

static int vdec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct u8500_vdec_dev *vdec;
	int ret;

	vdec = devm_kzalloc(dev, sizeof(*vdec), GFP_KERNEL);
	if (!vdec)
		return -ENOMEM;

	vdec->dev = dev;
	mutex_init(&vdec->dev_mutex);
	mutex_init(&vdec->hw_lock);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ret = of_reserved_mem_device_init(dev);
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to init reserved memory\n");

	vdec->wq = alloc_ordered_workqueue(VDEC_NAME, 0);
	if (!vdec->wq) {
		ret = -ENOMEM;
		goto err_rmem;
	}

	ret = v4l2_device_register(dev, &vdec->v4l2_dev);
	if (ret)
		goto err_wq;

	vdec->m2m_dev = v4l2_m2m_init(&vdec_m2m_ops);
	if (IS_ERR(vdec->m2m_dev)) {
		ret = PTR_ERR(vdec->m2m_dev);
		goto err_v4l2;
	}

	vdec->vdev.fops = &vdec_fops;
	vdec->vdev.ioctl_ops = &vdec_ioctl_ops;
	vdec->vdev.lock = &vdec->dev_mutex;
	vdec->vdev.release = video_device_release_empty;
	vdec->vdev.v4l2_dev = &vdec->v4l2_dev;
	vdec->vdev.vfl_dir = VFL_DIR_M2M;
	vdec->vdev.device_caps = V4L2_CAP_VIDEO_M2M | V4L2_CAP_STREAMING;
	strscpy(vdec->vdev.name, VDEC_NAME, sizeof(vdec->vdev.name));
	video_set_drvdata(&vdec->vdev, vdec);

	ret = video_register_device(&vdec->vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_m2m;

	platform_set_drvdata(pdev, vdec);
	dev_info(dev, "DB8500 SVA H.264 V4L2 M2M decoder registered as /dev/video%d (fw=%s)\n",
		 vdec->vdev.num, fw_prefix);
	return 0;

err_m2m:
	v4l2_m2m_release(vdec->m2m_dev);
err_v4l2:
	v4l2_device_unregister(&vdec->v4l2_dev);
err_wq:
	destroy_workqueue(vdec->wq);
err_rmem:
	of_reserved_mem_device_release(dev);
	return ret;
}

static void vdec_remove(struct platform_device *pdev)
{
	struct u8500_vdec_dev *vdec = platform_get_drvdata(pdev);

	video_unregister_device(&vdec->vdev);
	v4l2_m2m_release(vdec->m2m_dev);
	v4l2_device_unregister(&vdec->v4l2_dev);
	destroy_workqueue(vdec->wq);
	of_reserved_mem_device_release(&pdev->dev);
}

static const struct of_device_id vdec_of_match[] = {
	{ .compatible = "stericsson,db8500-vdec" },
	{ }
};
MODULE_DEVICE_TABLE(of, vdec_of_match);

static struct platform_driver vdec_driver = {
	.probe	= vdec_probe,
	.remove	= vdec_remove,
	.driver	= {
		.name		= VDEC_NAME,
		.of_match_table	= vdec_of_match,
	},
};
module_platform_driver(vdec_driver);

MODULE_DESCRIPTION("ST-Ericsson DB8500 SVA H.264 V4L2 M2M decoder");
MODULE_LICENSE("GPL");
