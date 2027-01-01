// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek registerless video decoder (VDEC), V4L2 stateless driver.
 *
 * The VDEC has no firmware: the CPU programs its registers for every
 * picture. This driver exposes it as a stateless memory-to-memory decoder
 * (H.264 or HEVC slices in, MM21 frames out) for MediaTek MT6739 and MT8163.
 */

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-contig.h>

#include "mtk-vdec.h"

/* ---- SoC tables ------------------------------------------------------- */

static const char *const mt8163_clk_names[] = {
	"smi_common", "vdec", "larb",
};

static const struct mvdec_soc_data mt8163_vdec_data = {
	.card		= "MT8163 VDEC",
	.win_base	= 0x16000000,
	.win_size	= 0x30000,
	.larb_base	= 0x16010000,
	.off_gcon	= 0x00000,
	.off_misc	= 0x20000,
	.off_vld	= 0x21000,
	.off_vld_top	= 0x21800,
	.off_mc		= 0x22000,
	.off_avc_vld	= 0x23000,
	.off_mv		= 0x24000,
	.off_pp		= 0x25000,
	.off_hevc_vld	= 0x28000,
	.max_rate	= 500000000UL,
	.clk_names	= mt8163_clk_names,
	.num_clks	= ARRAY_SIZE(mt8163_clk_names),
	.has_vcodec_sel	= false,
	.has_mt6739_smi	= false,
	/* Exact MT8163 (VAL_CHIP_NAME_MT8163 = 19) reset masks from libvcodecdrv.so */
	.h264 = {
		.misc_c8	= 0x1f7,
		.misc_cc	= 0x53e20180,
		.misc_178	= 0x60,
		.misc_04	= 0x10,
		.misc_160	= 0x65ff10,
		.avld_280	= 0xbfdfb2f7,
		.gcon_reset	= true,
		.gcon_18	= true,
		.vld_ec_bit28	= false,
	},
	.hevc = {
		.misc_c8	= 0xfeff,
		.misc_cc	= 0x77e30182,
		.misc_178	= 0xfffffa60,
		.misc_04	= 0x10,
		.gcon_18	= true,
	},
};

static const char *const mt6739_clk_names[] = {
	"vdec", "venc", "larb", "jpgenc",
};

static const struct mvdec_soc_data mt6739_vdec_data = {
	.card		= "MT6739 VDEC",
	.win_base	= 0x17000000,
	.win_size	= 0x50000,
	.larb_base	= 0x17010000,
	.off_gcon	= 0x00000,
	.off_vld	= 0x40000,
	.off_vld_top	= 0x40800,
	.off_mc		= 0x41000,
	.off_avc_vld	= 0x42000,
	.off_mv		= 0x43000,
	.off_pp		= 0x44000,
	.off_misc	= 0x45000,
	.off_hevc_vld	= 0x48000,
	.max_rate	= 338000000UL,
	.clk_names	= mt6739_clk_names,
	.num_clks	= ARRAY_SIZE(mt6739_clk_names),
	.has_vcodec_sel	= true,
	.has_mt6739_smi	= true,
	.h264 = {
		.misc_c8	= 0x1f7,
		.misc_cc	= 0x53e30180,
		.misc_178	= 0xffffffe1,
		.misc_04	= 0x10,
		.misc_160	= 0x65ff10,
		.post_reset_us	= 1000,
		.gcon_reset	= false,
		.gcon_18	= false,
		.vld_ec_bit28	= true,
	},
	.hevc = {
		.misc_c8	= 0xff,
		.misc_cc	= 0x77e30180,
		.misc_178	= 0x60,
		.misc_04	= 0x100,
		.gcon_18	= false,
	},
};

/* ---- shared HW helpers ------------------------------------------------ */

/*
 * Vendor VCODEC_LOCKHW for MT6739: route the shared VDEC/VENC/JPEG codec mux
 * to the decoder before touching the decode engine.
 */
int mvdec_lockhw(struct mvdec_dev *vdev)
{
	u32 val, sel;
	int ret;

	if (!vdev->soc->has_vcodec_sel)
		return 0;

	sel = mvdec_read(vdev, MVDEC_GCON(vdev) + 0x20);
	if (sel == 0) {
		mvdec_write(vdev, MVDEC_GCON(vdev) + 0x20, 0x2);
		ret = readl_poll_timeout_atomic(vdev->base + MVDEC_GCON(vdev) + 0x20,
						val, (val & 0x2) == 0x2,
						1, 10000);
		if (ret)
			return ret;
	}
	/* Vendor writes 1 here for every decoder (0 for the encoders). */
	mvdec_write(vdev, MVDEC_GCON(vdev) + 0x10, 1);
	return 0;
}

/* ---- formats ---------------------------------------------------------- */

static bool mvdec_is_h264(u32 fourcc)
{
	return fourcc == V4L2_PIX_FMT_H264_SLICE;
}

/*
 * HEVC frames are padded to 64x64 CTBs and H.264 frames to 16x32 tiles.
 */
static void mvdec_fill_dst(struct v4l2_pix_format_mplane *pix, u32 codec)
{
	unsigned int w, h;

	if (mvdec_is_h264(codec)) {
		w = ALIGN(pix->width, 16);
		h = ALIGN(pix->height, 32);
	} else {
		w = ALIGN(pix->width, 64);
		h = ALIGN(pix->height, 64);
	}

	pix->pixelformat = V4L2_PIX_FMT_MM21;
	pix->num_planes = 2;
	pix->field = V4L2_FIELD_NONE;
	pix->colorspace = V4L2_COLORSPACE_REC709;
	pix->plane_fmt[0].bytesperline = w;
	pix->plane_fmt[0].sizeimage = w * h;
	pix->plane_fmt[1].bytesperline = w;
	pix->plane_fmt[1].sizeimage = w * h / 2;
}

static void mvdec_clamp(struct v4l2_pix_format_mplane *pix)
{
	pix->width = clamp(pix->width, MVDEC_MIN_SIZE, MVDEC_MAX_WIDTH);
	pix->height = clamp(pix->height, MVDEC_MIN_SIZE, MVDEC_MAX_HEIGHT);
}

static void mvdec_fill_src(struct v4l2_pix_format_mplane *pix)
{
	mvdec_clamp(pix);
	if (!mvdec_is_h264(pix->pixelformat))
		pix->pixelformat = V4L2_PIX_FMT_HEVC_SLICE;
	pix->num_planes = 1;
	pix->field = V4L2_FIELD_NONE;
	pix->plane_fmt[0].bytesperline = 0;
	if (pix->plane_fmt[0].sizeimage < SZ_64K)
		pix->plane_fmt[0].sizeimage = max_t(u32, SZ_1M,
						    pix->width * pix->height);
}

static int mvdec_querycap(struct file *file, void *priv,
			  struct v4l2_capability *cap)
{
	struct mvdec_dev *vdev = video_drvdata(file);

	strscpy(cap->driver, MVDEC_NAME, sizeof(cap->driver));
	strscpy(cap->card, vdev->soc->card, sizeof(cap->card));
	strscpy(cap->bus_info, "platform:" MVDEC_NAME, sizeof(cap->bus_info));
	return 0;
}

static int mvdec_enum_fmt_out(struct file *file, void *priv,
			      struct v4l2_fmtdesc *f)
{
	static const u32 fmts[] = {
		V4L2_PIX_FMT_H264_SLICE, V4L2_PIX_FMT_HEVC_SLICE,
	};

	if (f->index >= ARRAY_SIZE(fmts))
		return -EINVAL;
	f->pixelformat = fmts[f->index];
	return 0;
}

static int mvdec_enum_fmt_cap(struct file *file, void *priv,
			      struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_MM21;
	return 0;
}

static int mvdec_enum_framesizes(struct file *file, void *priv,
				 struct v4l2_frmsizeenum *fs)
{
	if (fs->index || (fs->pixel_format != V4L2_PIX_FMT_HEVC_SLICE &&
			  fs->pixel_format != V4L2_PIX_FMT_H264_SLICE))
		return -EINVAL;
	fs->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fs->stepwise.min_width = MVDEC_MIN_SIZE;
	fs->stepwise.max_width = MVDEC_MAX_WIDTH;
	fs->stepwise.step_width = 16;
	fs->stepwise.min_height = MVDEC_MIN_SIZE;
	fs->stepwise.max_height = MVDEC_MAX_HEIGHT;
	fs->stepwise.step_height = 16;
	return 0;
}

static int mvdec_g_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	f->fmt.pix_mp = fh_to_ctx(file_to_v4l2_fh(file))->src_fmt;
	return 0;
}

static int mvdec_g_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	f->fmt.pix_mp = fh_to_ctx(file_to_v4l2_fh(file))->dst_fmt;
	return 0;
}

static int mvdec_try_fmt_out(struct file *file, void *priv,
			     struct v4l2_format *f)
{
	mvdec_fill_src(&f->fmt.pix_mp);
	return 0;
}

static int mvdec_try_fmt_cap(struct file *file, void *priv,
			     struct v4l2_format *f)
{
	struct mvdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;

	/* The capture size follows the coded size of the output queue. */
	pix->width = ctx->src_fmt.width;
	pix->height = ctx->src_fmt.height;
	mvdec_fill_dst(pix, ctx->src_fmt.pixelformat);
	return 0;
}

static int mvdec_s_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	struct mvdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	struct vb2_queue *vq;

	vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);
	if (vb2_is_busy(vq))
		return -EBUSY;
	mvdec_fill_src(&f->fmt.pix_mp);
	ctx->src_fmt = f->fmt.pix_mp;
	ctx->dst_fmt.width = ctx->src_fmt.width;
	ctx->dst_fmt.height = ctx->src_fmt.height;
	mvdec_fill_dst(&ctx->dst_fmt, ctx->src_fmt.pixelformat);
	return 0;
}

static int mvdec_s_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct mvdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	struct vb2_queue *vq;

	vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);
	if (vb2_is_busy(vq))
		return -EBUSY;
	mvdec_try_fmt_cap(file, priv, f);
	ctx->dst_fmt = f->fmt.pix_mp;
	return 0;
}

static const struct v4l2_ioctl_ops mvdec_ioctl_ops = {
	.vidioc_querycap		= mvdec_querycap,
	.vidioc_enum_framesizes		= mvdec_enum_framesizes,
	.vidioc_enum_fmt_vid_cap	= mvdec_enum_fmt_cap,
	.vidioc_g_fmt_vid_cap_mplane	= mvdec_g_fmt_cap,
	.vidioc_try_fmt_vid_cap_mplane	= mvdec_try_fmt_cap,
	.vidioc_s_fmt_vid_cap_mplane	= mvdec_s_fmt_cap,
	.vidioc_enum_fmt_vid_out	= mvdec_enum_fmt_out,
	.vidioc_g_fmt_vid_out_mplane	= mvdec_g_fmt_out,
	.vidioc_try_fmt_vid_out_mplane	= mvdec_try_fmt_out,
	.vidioc_s_fmt_vid_out_mplane	= mvdec_s_fmt_out,

	.vidioc_reqbufs			= v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf		= v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf			= v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf			= v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf		= v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs		= v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf			= v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon		= v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff		= v4l2_m2m_ioctl_streamoff,

	.vidioc_decoder_cmd		= v4l2_m2m_ioctl_stateless_decoder_cmd,
	.vidioc_try_decoder_cmd		= v4l2_m2m_ioctl_stateless_try_decoder_cmd,

	.vidioc_subscribe_event		= v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event	= v4l2_event_unsubscribe,
};

/* ---- controls --------------------------------------------------------- */

static const struct v4l2_ctrl_config mvdec_ctrls[] = {
	{ .id = V4L2_CID_STATELESS_HEVC_SPS },
	{ .id = V4L2_CID_STATELESS_HEVC_PPS },
	{ .id = V4L2_CID_STATELESS_HEVC_SLICE_PARAMS,
	  .dims = { MVDEC_MAX_SLICES } },
	{ .id = V4L2_CID_STATELESS_HEVC_SCALING_MATRIX },
	{ .id = V4L2_CID_STATELESS_HEVC_DECODE_PARAMS },
	{ .id = V4L2_CID_STATELESS_HEVC_DECODE_MODE,
	  .min = V4L2_STATELESS_HEVC_DECODE_MODE_FRAME_BASED,
	  .max = V4L2_STATELESS_HEVC_DECODE_MODE_FRAME_BASED,
	  .def = V4L2_STATELESS_HEVC_DECODE_MODE_FRAME_BASED },
	{ .id = V4L2_CID_STATELESS_HEVC_START_CODE,
	  .min = V4L2_STATELESS_HEVC_START_CODE_ANNEX_B,
	  .max = V4L2_STATELESS_HEVC_START_CODE_ANNEX_B,
	  .def = V4L2_STATELESS_HEVC_START_CODE_ANNEX_B },
	{ .id = V4L2_CID_STATELESS_H264_SPS },
	{ .id = V4L2_CID_STATELESS_H264_PPS },
	{ .id = V4L2_CID_STATELESS_H264_SCALING_MATRIX },
	{ .id = V4L2_CID_STATELESS_H264_DECODE_PARAMS },
	{ .id = V4L2_CID_STATELESS_H264_DECODE_MODE,
	  .min = V4L2_STATELESS_H264_DECODE_MODE_FRAME_BASED,
	  .max = V4L2_STATELESS_H264_DECODE_MODE_FRAME_BASED,
	  .def = V4L2_STATELESS_H264_DECODE_MODE_FRAME_BASED },
	{ .id = V4L2_CID_STATELESS_H264_START_CODE,
	  .min = V4L2_STATELESS_H264_START_CODE_ANNEX_B,
	  .max = V4L2_STATELESS_H264_START_CODE_ANNEX_B,
	  .def = V4L2_STATELESS_H264_START_CODE_ANNEX_B },
	{ .id = V4L2_CID_MPEG_VIDEO_H264_PROFILE,
	  .min = V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE,
	  .max = V4L2_MPEG_VIDEO_H264_PROFILE_HIGH,
	  .menu_skip_mask = BIT(V4L2_MPEG_VIDEO_H264_PROFILE_EXTENDED),
	  .def = V4L2_MPEG_VIDEO_H264_PROFILE_MAIN },
	{ .id = V4L2_CID_MPEG_VIDEO_HEVC_PROFILE,
	  .min = V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN,
	  .max = V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN,
	  .def = V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN },
};

static int mvdec_init_ctrls(struct mvdec_ctx *ctx)
{
	unsigned int i;

	v4l2_ctrl_handler_init(&ctx->hdl, ARRAY_SIZE(mvdec_ctrls));
	for (i = 0; i < ARRAY_SIZE(mvdec_ctrls); i++)
		v4l2_ctrl_new_custom(&ctx->hdl, &mvdec_ctrls[i], NULL);
	if (ctx->hdl.error) {
		int ret = ctx->hdl.error;

		v4l2_ctrl_handler_free(&ctx->hdl);
		return ret;
	}
	ctx->fh.ctrl_handler = &ctx->hdl;
	return v4l2_ctrl_handler_setup(&ctx->hdl);
}

static const void *mvdec_ctrl(struct mvdec_ctx *ctx, u32 id, unsigned int *elems)
{
	struct v4l2_ctrl *c = v4l2_ctrl_find(&ctx->hdl, id);

	if (!c)
		return NULL;
	if (elems)
		*elems = c->elems;
	return c->p_cur.p;
}

/* ---- queues ----------------------------------------------------------- */

static int mvdec_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
			     unsigned int *num_planes, unsigned int sizes[],
			     struct device *alloc_devs[])
{
	struct mvdec_ctx *ctx = vb2_get_drv_priv(vq);
	struct v4l2_pix_format_mplane *pix = V4L2_TYPE_IS_OUTPUT(vq->type) ?
		&ctx->src_fmt : &ctx->dst_fmt;
	unsigned int i;

	if (*num_planes) {
		if (*num_planes != pix->num_planes)
			return -EINVAL;
		for (i = 0; i < pix->num_planes; i++)
			if (sizes[i] < pix->plane_fmt[i].sizeimage)
				return -EINVAL;
		return 0;
	}
	*num_planes = pix->num_planes;
	for (i = 0; i < pix->num_planes; i++)
		sizes[i] = pix->plane_fmt[i].sizeimage;
	return 0;
}

static int mvdec_buf_prepare(struct vb2_buffer *vb)
{
	struct mvdec_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct v4l2_pix_format_mplane *pix = V4L2_TYPE_IS_OUTPUT(vb->type) ?
		&ctx->src_fmt : &ctx->dst_fmt;
	unsigned int i;

	for (i = 0; i < pix->num_planes; i++) {
		if (vb2_plane_size(vb, i) < pix->plane_fmt[i].sizeimage)
			return -EINVAL;
		if (!V4L2_TYPE_IS_OUTPUT(vb->type))
			vb2_set_plane_payload(vb, i, pix->plane_fmt[i].sizeimage);
	}
	return 0;
}

static int mvdec_buf_out_validate(struct vb2_buffer *vb)
{
	to_vb2_v4l2_buffer(vb)->field = V4L2_FIELD_NONE;
	return 0;
}

static void mvdec_buf_queue(struct vb2_buffer *vb)
{
	struct mvdec_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, to_vb2_v4l2_buffer(vb));
}

static void mvdec_buf_request_complete(struct vb2_buffer *vb)
{
	struct mvdec_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_ctrl_request_complete(vb->req_obj.req, &ctx->hdl);
}

int mvdec_alloc_aux(struct mvdec_ctx *ctx, unsigned int idx, size_t size)
{
	struct mvdec_aux_buf *b;

	if (idx >= MVDEC_AUX_BUFS || ctx->aux[idx].cpu)
		return -EINVAL;
	b = &ctx->aux[idx];
	b->size = PAGE_ALIGN(size);
	b->cpu = dma_alloc_coherent(ctx->dev->dev, b->size, &b->dma, GFP_KERNEL);
	return b->cpu ? 0 : -ENOMEM;
}

static void mvdec_free_aux(struct mvdec_ctx *ctx)
{
	unsigned int i;

	for (i = 0; i < MVDEC_AUX_BUFS; i++) {
		if (!ctx->aux[i].cpu)
			continue;
		dma_free_coherent(ctx->dev->dev, ctx->aux[i].size, ctx->aux[i].cpu,
				  ctx->aux[i].dma);
		ctx->aux[i].cpu = NULL;
	}
}

static void mvdec_free_mv(struct mvdec_ctx *ctx)
{
	unsigned int i;

	for (i = 0; i < VIDEO_MAX_FRAME; i++) {
		if (!ctx->mv[i].cpu)
			continue;
		dma_free_coherent(ctx->dev->dev, ctx->mv[i].size, ctx->mv[i].cpu,
				  ctx->mv[i].dma);
		ctx->mv[i].cpu = NULL;
	}
}

static int mvdec_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct mvdec_ctx *ctx = vb2_get_drv_priv(vq);
	size_t size;
	unsigned int i;

	if (V4L2_TYPE_IS_OUTPUT(vq->type))
		return 0;

	memset(&ctx->hevc, 0, sizeof(ctx->hevc));
	memset(&ctx->h264, 0, sizeof(ctx->h264));
	/* One zeroed collocated-MV buffer per capture buffer. */
	if (mvdec_is_h264(ctx->src_fmt.pixelformat))
		size = mvdec_h264_mv_size(ctx->dst_fmt.width, ctx->dst_fmt.height);
	else
		size = mvdec_hevc_mv_size(ctx->dst_fmt.width, ctx->dst_fmt.height);
	for (i = 0; size && i < vb2_get_num_buffers(vq) && i < VIDEO_MAX_FRAME; i++) {
		ctx->mv[i].size = size;
		ctx->mv[i].cpu = dma_alloc_coherent(ctx->dev->dev, size,
						    &ctx->mv[i].dma, GFP_KERNEL);
		if (!ctx->mv[i].cpu) {
			mvdec_free_mv(ctx);
			return -ENOMEM;
		}
	}
	if (mvdec_is_h264(ctx->src_fmt.pixelformat)) {
		int ret = mvdec_h264_start(ctx);

		if (ret) {
			mvdec_free_aux(ctx);
			mvdec_free_mv(ctx);
			return ret;
		}
	}
	return 0;
}

static void mvdec_stop_streaming(struct vb2_queue *vq)
{
	struct mvdec_ctx *ctx = vb2_get_drv_priv(vq);
	struct vb2_v4l2_buffer *vbuf;

	for (;;) {
		if (V4L2_TYPE_IS_OUTPUT(vq->type))
			vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
		else
			vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
		if (!vbuf)
			break;
		v4l2_ctrl_request_complete(vbuf->vb2_buf.req_obj.req, &ctx->hdl);
		v4l2_m2m_buf_done(vbuf, VB2_BUF_STATE_ERROR);
	}
	if (!V4L2_TYPE_IS_OUTPUT(vq->type)) {
		mvdec_free_mv(ctx);
		mvdec_free_aux(ctx);
	}
}

static const struct vb2_ops mvdec_qops = {
	.queue_setup		= mvdec_queue_setup,
	.buf_prepare		= mvdec_buf_prepare,
	.buf_out_validate	= mvdec_buf_out_validate,
	.buf_queue		= mvdec_buf_queue,
	.buf_request_complete	= mvdec_buf_request_complete,
	.start_streaming	= mvdec_start_streaming,
	.stop_streaming		= mvdec_stop_streaming,
};

static int mvdec_queue_init(void *priv, struct vb2_queue *src_vq,
			    struct vb2_queue *dst_vq)
{
	struct mvdec_ctx *ctx = priv;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->drv_priv = ctx;
	src_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src_vq->ops = &mvdec_qops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &ctx->vb_mutex;
	src_vq->dev = ctx->dev->dev;
	src_vq->supports_requests = true;
	src_vq->requires_requests = true;
	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	dst_vq->drv_priv = ctx;
	dst_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	dst_vq->ops = &mvdec_qops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &ctx->vb_mutex;
	dst_vq->dev = ctx->dev->dev;
	return vb2_queue_init(dst_vq);
}

/* ---- running a job ---------------------------------------------------- */

static const u32 mt6739_larb1_vc[11] = { 3, 1, 2, 1, 1, 3, 2, 1, 1, 1, 5 };

/* Vendor smi_configuration_mt6739: common init + profile. */
static const struct { u32 off, val; } mt6739_smi_common_init[] = {
	{ 0x100, 0xb }, { 0x220, 0x0 },
	{ 0x228, 0x6186186 }, { 0x22c, 0x6186 },
	{ 0x308, 0x6186186 }, { 0x30c, 0x6186 },
	{ 0x310, 0x6186186 }, { 0x314, 0x6186 },
	{ 0x318, 0x6186186 }, { 0x31c, 0x6186 },
	{ 0x320, 0x6186186 }, { 0x324, 0x6186 },
	{ 0x300, 0x4f1 }, { 0x444, 0x1 },
	{ 0x104, 0x12f6 }, { 0x108, 0x1000 }, { 0x10c, 0x1000 },
};

static void mvdec_prepare_smi(struct mvdec_dev *vdev)
{
	unsigned int i;

	if (vdev->soc->has_mt6739_smi) {
		bool mapped = device_iommu_mapped(vdev->dev);

		usleep_range(2000, 3000);
		for (i = 0; i < 11; i++) {
			u32 v = readl(vdev->larb + 0x380 + 4 * i);

			if (mapped)
				v |= BIT(0);
			else
				v &= ~BIT(0);
			writel(v, vdev->larb + 0x380 + 4 * i);
		}
		writel(0x1, vdev->larb + 0x40);
		for (i = 0; i < ARRAY_SIZE(mt6739_larb1_vc); i++)
			writel(mt6739_larb1_vc[i], vdev->larb + 0x200 + 4 * i);
		for (i = 0; i < ARRAY_SIZE(mt6739_smi_common_init); i++)
			writel(mt6739_smi_common_init[i].val,
			       vdev->smi_common + mt6739_smi_common_init[i].off);
		for (i = 0; i < 32; i++)
			writel(0, vdev->smi_common + 0xf80 + 4 * i);
		/* Enable SMI-common gate and both GALS bridges in MMSYS. */
		writel(BIT(0) | BIT(2) | BIT(3), vdev->mmsys + 0x104);
		wmb();
		return;
	}

	/* MT8163: physical CMA DMA passthrough on LARB1 (no M4U translation). */
	writel(0, vdev->larb + MVDEC_LARB_MMU_EN_8173);
	writel(0, vdev->larb + MVDEC_LARB_MMU_EN_8167);
	wmb();
}

static int mvdec_clks_enable(struct mvdec_dev *vdev)
{
	unsigned int i;
	int ret;

	for (i = 0; i < vdev->soc->num_clks; i++) {
		ret = clk_prepare_enable(vdev->clks[i]);
		if (ret) {
			while (i--)
				clk_disable_unprepare(vdev->clks[i]);
			return ret;
		}
	}
	return 0;
}

static void mvdec_clks_disable(struct mvdec_dev *vdev)
{
	unsigned int i = vdev->soc->num_clks;

	while (i--)
		clk_disable_unprepare(vdev->clks[i]);
}

static void mvdec_job_done(struct mvdec_dev *vdev, enum vb2_buffer_state state)
{
	struct mvdec_ctx *ctx = vdev->running;

	if (!ctx)
		return;
	dev_dbg(vdev->dev, "VDEC job done state %d\n", state);
	vdev->running = NULL;
	mvdec_clks_disable(vdev);
	pm_runtime_put_autosuspend(vdev->dev);
	v4l2_m2m_buf_done_and_job_finish(vdev->m2m_dev, ctx->fh.m2m_ctx, state);
}

static void mvdec_device_run(void *priv)
{
	struct mvdec_ctx *ctx = priv;
	struct mvdec_dev *vdev = ctx->dev;
	struct vb2_v4l2_buffer *src, *dst;
	bool h264 = mvdec_is_h264(ctx->src_fmt.pixelformat);
	struct mvdec_hevc_run run = {};
	struct mvdec_h264_run run264 = {};
	int ret;

	src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	dst = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	v4l2_ctrl_request_setup(src->vb2_buf.req_obj.req, &ctx->hdl);

	if (h264) {
		run264.sps = mvdec_ctrl(ctx, V4L2_CID_STATELESS_H264_SPS, NULL);
		run264.pps = mvdec_ctrl(ctx, V4L2_CID_STATELESS_H264_PPS, NULL);
		run264.scaling = mvdec_ctrl(ctx,
					    V4L2_CID_STATELESS_H264_SCALING_MATRIX,
					    NULL);
		run264.decode = mvdec_ctrl(ctx,
					   V4L2_CID_STATELESS_H264_DECODE_PARAMS,
					   NULL);
	} else {
		run.sps = mvdec_ctrl(ctx, V4L2_CID_STATELESS_HEVC_SPS, NULL);
		run.pps = mvdec_ctrl(ctx, V4L2_CID_STATELESS_HEVC_PPS, NULL);
		run.slices = mvdec_ctrl(ctx, V4L2_CID_STATELESS_HEVC_SLICE_PARAMS,
					&run.num_slices);
		run.decode = mvdec_ctrl(ctx, V4L2_CID_STATELESS_HEVC_DECODE_PARAMS,
					NULL);
		run.scaling = mvdec_ctrl(ctx,
					 V4L2_CID_STATELESS_HEVC_SCALING_MATRIX,
					 NULL);
	}
	v4l2_m2m_buf_copy_metadata(src, dst, false);

	ret = pm_runtime_resume_and_get(vdev->dev);
	if (ret)
		goto err_request;
	ret = mvdec_clks_enable(vdev);
	if (ret)
		goto err_pm;

	mvdec_prepare_smi(vdev);

	vdev->running = ctx;
	if (h264)
		ret = mvdec_h264_run(ctx, src, dst, &run264);
	else
		ret = mvdec_hevc_run(ctx, src, dst, &run);
	v4l2_ctrl_request_complete(src->vb2_buf.req_obj.req, &ctx->hdl);
	if (ret) {
		dev_dbg(vdev->dev, "decode not started: %d\n", ret);
		mvdec_job_done(vdev, VB2_BUF_STATE_ERROR);
		return;
	}
	schedule_delayed_work(&vdev->watchdog,
			      msecs_to_jiffies(MVDEC_TIMEOUT_MS));
	return;

err_pm:
	pm_runtime_put_autosuspend(vdev->dev);
err_request:
	v4l2_ctrl_request_complete(src->vb2_buf.req_obj.req, &ctx->hdl);
	v4l2_m2m_buf_done_and_job_finish(vdev->m2m_dev, ctx->fh.m2m_ctx,
					 VB2_BUF_STATE_ERROR);
}

static irqreturn_t mvdec_irq(int irq, void *data)
{
	struct mvdec_dev *vdev = data;
	u32 cfg = MVDEC_MISC(vdev) + MVDEC_MISC_IRQ_CFG;

	dev_dbg(vdev->dev, "VDEC irq status %08x\n", mvdec_read(vdev, cfg));
	/* The CPU clears the decoder interrupt through MISC+0xA4. */
	mvdec_write(vdev, cfg, mvdec_read(vdev, cfg) | 0x11);
	mvdec_write(vdev, cfg, mvdec_read(vdev, cfg) & ~0x10);
	return vdev->running ? IRQ_WAKE_THREAD : IRQ_HANDLED;
}

static irqreturn_t mvdec_irq_thread(int irq, void *data)
{
	struct mvdec_dev *vdev = data;

	if (!cancel_delayed_work(&vdev->watchdog))
		return IRQ_HANDLED;
	mvdec_job_done(vdev, VB2_BUF_STATE_DONE);
	return IRQ_HANDLED;
}

static void mvdec_watchdog(struct work_struct *work)
{
	struct mvdec_dev *vdev = container_of(to_delayed_work(work),
					      struct mvdec_dev, watchdog);

	dev_err(vdev->dev, "decode timed out\n");
	mvdec_job_done(vdev, VB2_BUF_STATE_ERROR);
}

static const struct v4l2_m2m_ops mvdec_m2m_ops = {
	.device_run	= mvdec_device_run,
};

/* ---- file operations -------------------------------------------------- */

static int mvdec_open(struct file *file)
{
	struct mvdec_dev *vdev = video_drvdata(file);
	struct mvdec_ctx *ctx;
	int ret;

	ctx = kvzalloc_obj(*ctx);
	if (!ctx)
		return -ENOMEM;
	if (mutex_lock_interruptible(&vdev->lock)) {
		kvfree(ctx);
		return -ERESTARTSYS;
	}
	v4l2_fh_init(&ctx->fh, video_devdata(file));
	ctx->dev = vdev;
	mutex_init(&ctx->vb_mutex);
	ret = mvdec_init_ctrls(ctx);
	if (ret)
		goto err_fh;
	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(vdev->m2m_dev, ctx, mvdec_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		goto err_ctrls;
	}
	ctx->src_fmt.width = 1920;
	ctx->src_fmt.height = 1088;
	mvdec_fill_src(&ctx->src_fmt);
	ctx->dst_fmt.width = ctx->src_fmt.width;
	ctx->dst_fmt.height = ctx->src_fmt.height;
	mvdec_fill_dst(&ctx->dst_fmt, ctx->src_fmt.pixelformat);
	v4l2_fh_add(&ctx->fh, file);
	mutex_unlock(&vdev->lock);
	return 0;

err_ctrls:
	v4l2_ctrl_handler_free(&ctx->hdl);
err_fh:
	v4l2_fh_exit(&ctx->fh);
	mutex_unlock(&vdev->lock);
	kvfree(ctx);
	return ret;
}

static int mvdec_release(struct file *file)
{
	struct mvdec_dev *vdev = video_drvdata(file);
	struct mvdec_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));

	v4l2_fh_del(&ctx->fh, file);
	v4l2_fh_exit(&ctx->fh);
	mutex_lock(&vdev->lock);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	mutex_unlock(&vdev->lock);
	v4l2_ctrl_handler_free(&ctx->hdl);
	mvdec_free_mv(ctx);
	mvdec_free_aux(ctx);
	kvfree(ctx);
	return 0;
}

static const struct v4l2_file_operations mvdec_fops = {
	.owner		= THIS_MODULE,
	.open		= mvdec_open,
	.release	= mvdec_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

static int mvdec_request_validate(struct media_request *req)
{
	if (vb2_request_buffer_cnt(req) != 1)
		return -EINVAL;
	return vb2_request_validate(req);
}

static const struct media_device_ops mvdec_media_ops = {
	.req_validate	= mvdec_request_validate,
	.req_queue	= v4l2_m2m_request_queue,
};

/* ---- probe ------------------------------------------------------------ */

static int mvdec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct mvdec_soc_data *soc = of_device_get_match_data(dev);
	struct mvdec_dev *vdev;
	unsigned long rate;
	unsigned int i;
	int ret;

	if (!soc)
		return -ENODEV;

	vdev = devm_kzalloc(dev, sizeof(*vdev), GFP_KERNEL);
	if (!vdev)
		return -ENOMEM;
	vdev->dev = dev;
	vdev->soc = soc;
	mutex_init(&vdev->lock);
	INIT_DELAYED_WORK(&vdev->watchdog, mvdec_watchdog);

	vdev->base = devm_ioremap(dev, soc->win_base, soc->win_size);
	vdev->larb = devm_ioremap(dev, soc->larb_base, SZ_4K);
	if (!vdev->base || !vdev->larb)
		return -ENOMEM;
	if (soc->has_mt6739_smi) {
		vdev->mmsys = devm_ioremap(dev, 0x14000000, SZ_4K);
		vdev->smi_common = devm_ioremap(dev, 0x14002000, SZ_4K);
		if (!vdev->mmsys || !vdev->smi_common)
			return -ENOMEM;
	}
	for (i = 0; i < soc->num_clks; i++) {
		vdev->clks[i] = devm_clk_get(dev, soc->clk_names[i]);
		if (IS_ERR(vdev->clks[i]))
			return PTR_ERR(vdev->clks[i]);
		if (!strcmp(soc->clk_names[i], "vdec"))
			vdev->vdec_clk = vdev->clks[i];
	}
	if (!vdev->vdec_clk)
		return -EINVAL;
	rate = clk_get_rate(vdev->vdec_clk);
	if (!rate || rate > soc->max_rate)
		return dev_err_probe(dev, -ERANGE, "vdec clock %lu Hz\n", rate);
	vdev->irq = platform_get_irq(pdev, 0);
	if (vdev->irq < 0)
		return vdev->irq;
	ret = devm_request_threaded_irq(dev, vdev->irq, mvdec_irq,
					mvdec_irq_thread, 0, MVDEC_NAME, vdev);
	if (ret)
		return ret;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	pm_runtime_set_autosuspend_delay(dev, 100);
	pm_runtime_use_autosuspend(dev);
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = v4l2_device_register(dev, &vdev->v4l2_dev);
	if (ret)
		return ret;
	vdev->m2m_dev = v4l2_m2m_init(&mvdec_m2m_ops);
	if (IS_ERR(vdev->m2m_dev)) {
		ret = PTR_ERR(vdev->m2m_dev);
		goto err_v4l2;
	}

	vdev->mdev.dev = dev;
	strscpy(vdev->mdev.model, MVDEC_NAME, sizeof(vdev->mdev.model));
	strscpy(vdev->mdev.bus_info, "platform:" MVDEC_NAME,
		sizeof(vdev->mdev.bus_info));
	media_device_init(&vdev->mdev);
	vdev->mdev.ops = &mvdec_media_ops;
	vdev->v4l2_dev.mdev = &vdev->mdev;

	vdev->vfd = (struct video_device) {
		.name		= MVDEC_NAME,
		.vfl_dir	= VFL_DIR_M2M,
		.fops		= &mvdec_fops,
		.ioctl_ops	= &mvdec_ioctl_ops,
		.minor		= -1,
		.release	= video_device_release_empty,
		.lock		= &vdev->lock,
		.v4l2_dev	= &vdev->v4l2_dev,
		.device_caps	= V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING,
	};
	video_set_drvdata(&vdev->vfd, vdev);
	ret = video_register_device(&vdev->vfd, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_m2m;
	ret = v4l2_m2m_register_media_controller(vdev->m2m_dev, &vdev->vfd,
						 MEDIA_ENT_F_PROC_VIDEO_DECODER);
	if (ret)
		goto err_vfd;
	ret = media_device_register(&vdev->mdev);
	if (ret)
		goto err_mc;

	platform_set_drvdata(pdev, vdev);
	dev_info(dev, "%s registered as /dev/video%d, vdec clock %lu Hz\n",
		 soc->card, vdev->vfd.num, rate);
	return 0;

err_mc:
	v4l2_m2m_unregister_media_controller(vdev->m2m_dev);
err_vfd:
	video_unregister_device(&vdev->vfd);
err_m2m:
	v4l2_m2m_release(vdev->m2m_dev);
err_v4l2:
	v4l2_device_unregister(&vdev->v4l2_dev);
	return ret;
}

static void mvdec_remove(struct platform_device *pdev)
{
	struct mvdec_dev *vdev = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&vdev->watchdog);
	media_device_unregister(&vdev->mdev);
	v4l2_m2m_unregister_media_controller(vdev->m2m_dev);
	media_device_cleanup(&vdev->mdev);
	video_unregister_device(&vdev->vfd);
	v4l2_m2m_release(vdev->m2m_dev);
	v4l2_device_unregister(&vdev->v4l2_dev);
}

static const struct of_device_id mvdec_of_match[] = {
	{ .compatible = "mediatek,mt6739-vcodec-dec", .data = &mt6739_vdec_data },
	{ .compatible = "mediatek,mt8163-vcodec-dec", .data = &mt8163_vdec_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mvdec_of_match);

static struct platform_driver mvdec_driver = {
	.probe	= mvdec_probe,
	.remove	= mvdec_remove,
	.driver	= {
		.name		= MVDEC_NAME,
		.of_match_table	= mvdec_of_match,
	},
};
module_platform_driver(mvdec_driver);

MODULE_DESCRIPTION("MediaTek MT6739/MT8163 V4L2 stateless video decoder");
MODULE_LICENSE("GPL");
