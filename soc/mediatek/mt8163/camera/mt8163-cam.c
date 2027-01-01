// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT8163 V4L2 camera capture driver (IMGSYS / SENINF / CSI0+CSI1 /
 * CAM_TG1 / IMGO DMA) with 24 MHz CMMCLK provider.
 *
 * Exposes one V4L2 capture video device (/dev/video*) per bound MIPI CSI-2
 * sensor subdevice (e.g. rear OV5670 on port@0 CSI0/SENINF1 2-lane and
 * front OV2680 on port@1 CSI1/SENINF2 1-lane).  Frames are captured into
 * vb2-dma-contig buffers via ISP IMGO DMA and completed by the CAM0 IRQ,
 * delivering standard V4L2_PIX_FMT_SBGGR10 (16-bit LE, 0..1023).
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>

#include <media/media-device.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-subdev.h>
#include <media/videobuf2-dma-contig.h>
#include <media/videobuf2-v4l2.h>

#define MT8163_CAM_MAX_PORTS	2
#define MT8163_CMMCLK_HZ	24000000UL

/* TOPCKGEN CLK_CFG_2 (CAMTG_SEL) */
#define TOP_CLK_CFG_2_SET	0x0064
#define TOP_CLK_CFG_2_CLR	0x0068

/* IMGSYS CG */
#define IMG_CG_CLR		0x008

/* ISP / CAM offsets */
#define CAM_CTL_EN1		0x004
#define CAM_CTL_DMA_EN		0x00c
#define CAM_CTL_FMT_SEL		0x010
#define CAM_CTL_INT_EN		0x020
#define CAM_CTL_INT_STATUS	0x024
#define CAM_CTL_DMA_INT		0x028
#define CAM_CTL_SW_CTL		0x05c
#define CAM_CTL_TCM_EN		0x06c
#define IMGO_FBC		0x0f4
#define CAM_CTL_CLK_EN		0x150
#define IMGO_BASE_ADDR		0x300
#define IMGO_OFST_ADDR		0x304
#define IMGO_XSIZE		0x308
#define IMGO_YSIZE		0x30c
#define IMGO_STRIDE		0x310
#define IMGO_CON		0x314
#define IMGO_CON2		0x318
#define IMGO_CROP		0x31c
#define IMGO_ERR_STAT		0x3c4
#define TG1_SEN_MODE		0x410
#define TG1_VF_CON		0x414
#define TG1_SEN_GRAB_PXL	0x418
#define TG1_SEN_GRAB_LIN	0x41c

#define ISP_SW_RST_TRIG		BIT(0)
#define ISP_SW_RST_STATUS	BIT(1)
#define ISP_HW_RST		BIT(2)

#define ISP_INT_PASS1_TG1_DON	BIT(10)
#define ISP_INT_FBC_IMGO_DONE	BIT(28)

/* SENINF offsets */
#define SENINF_TOP_CTRL		0x000
#define SENINF_TOP_MUX_CTRL	0x008
#define SENINF1_CTRL		0x100
#define SENINF1_MUX_CTRL	0x120
#define SENINF_TG1_PH_CNT	0x200
#define SENINF_TG1_SEN_CK	0x204
#define SENINF2_CTRL		0x500

struct mt8163_cam_buf {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
	dma_addr_t dma_addr;
};

struct mt8163_cam;

struct mt8163_cam_port {
	struct mt8163_cam *cam;
	unsigned int id;		/* 0 = CSI0/SENINF1, 1 = CSI1/SENINF2 */
	unsigned int lanes;
	struct v4l2_subdev *sd;
	struct video_device vdev;
	struct media_pad pad;
	struct vb2_queue vb2_q;
	struct mutex lock;
	struct v4l2_pix_format pix;
	u32 mbus_code;

	struct list_head queued_bufs;
	struct mt8163_cam_buf *active_buf;
	unsigned int sequence;
	bool streaming;
};

struct mt8163_cam_asc {
	struct v4l2_async_connection asc;
	struct mt8163_cam_port *port;
};

struct mt8163_cam {
	struct device *dev;
	void __iomem *isp;
	void __iomem *seninf;
	void __iomem *imgsys;
	void __iomem *larb2;
	void __iomem *csi0;
	void __iomem *csi1;
	struct regmap *topckgen;
	struct clk *clk_cam_mdp;
	struct clk *clk_univpll_d26;
	int irq;

	struct clk_hw mclk_hw;
	struct mutex mclk_lock;
	unsigned int mclk_refcnt;

	struct v4l2_device v4l2_dev;
	struct media_device mdev;
	bool mdev_registered;
	struct v4l2_async_notifier notifier;
	struct mt8163_cam_port ports[MT8163_CAM_MAX_PORTS];

	struct mutex hw_lock;		/* serializes active streaming port */
	spinlock_t irq_lock;		/* protects active_port / active_buf */
	struct mt8163_cam_port *active_port;
};

/* ---------- 24 MHz CMMCLK provider (GPIO 119 / SENINF_TG1_PH_CNT) ---------- */

static int mt8163_cmmclk_prepare(struct clk_hw *hw)
{
	struct mt8163_cam *cam = container_of(hw, struct mt8163_cam, mclk_hw);
	int ret;

	mutex_lock(&cam->mclk_lock);
	if (cam->mclk_refcnt == 0) {
		ret = clk_prepare_enable(cam->clk_cam_mdp);
		if (ret)
			goto err_unlock;
		ret = clk_prepare_enable(cam->clk_univpll_d26);
		if (ret) {
			clk_disable_unprepare(cam->clk_cam_mdp);
			goto err_unlock;
		}
		/* Select univpll_d26 (48 MHz) for CAMTG_SEL and ungate */
		regmap_write(cam->topckgen, TOP_CLK_CFG_2_CLR, 0x000000ff);
		regmap_write(cam->topckgen, TOP_CLK_CFG_2_SET, 0x00000001);
		writel(0xffffffff, cam->imgsys + IMG_CG_CLR);
		writel(0x00000300, cam->seninf + SENINF_TOP_CTRL);
		writel(0x00000001, cam->seninf + SENINF1_CTRL);
		/* 48 MHz / 2 = 24 MHz */
		writel(0x00010001, cam->seninf + SENINF_TG1_SEN_CK);
		writel(0xa0000001, cam->seninf + SENINF_TG1_PH_CNT);
		usleep_range(5000, 6000);
	}
	cam->mclk_refcnt++;
	mutex_unlock(&cam->mclk_lock);
	return 0;

err_unlock:
	mutex_unlock(&cam->mclk_lock);
	return ret;
}

static void mt8163_cmmclk_unprepare(struct clk_hw *hw)
{
	struct mt8163_cam *cam = container_of(hw, struct mt8163_cam, mclk_hw);

	mutex_lock(&cam->mclk_lock);
	if (cam->mclk_refcnt > 0 && --cam->mclk_refcnt == 0) {
		writel(0x00000000, cam->seninf + SENINF_TG1_PH_CNT);
		clk_disable_unprepare(cam->clk_univpll_d26);
		clk_disable_unprepare(cam->clk_cam_mdp);
	}
	mutex_unlock(&cam->mclk_lock);
}

static int mt8163_cmmclk_is_prepared(struct clk_hw *hw)
{
	struct mt8163_cam *cam = container_of(hw, struct mt8163_cam, mclk_hw);

	return cam->mclk_refcnt > 0;
}

static unsigned long mt8163_cmmclk_recalc_rate(struct clk_hw *hw,
					       unsigned long parent_rate)
{
	return MT8163_CMMCLK_HZ;
}

static const struct clk_ops mt8163_cmmclk_ops = {
	.prepare = mt8163_cmmclk_prepare,
	.unprepare = mt8163_cmmclk_unprepare,
	.is_prepared = mt8163_cmmclk_is_prepared,
	.recalc_rate = mt8163_cmmclk_recalc_rate,
};

/* ---------- CSI / SENINF / ISP hardware programming ---------- */

static void mt8163_cam_init_csi(struct mt8163_cam *cam, unsigned int port_id,
				unsigned int lanes)
{
	void __iomem *ana = (port_id == 0) ? cam->csi0 : cam->csi1;
	u32 sen_off = (port_id == 0) ? 0x000 : 0x400;
	u32 lane_mask = (1u << clamp_t(u32, lanes, 1, 4)) - 1u;
	u32 v, r;

	writel(0xffffffff, cam->imgsys + IMG_CG_CLR);

	/* Exact analog + digital CSI2 init from stock libcam.halsensor.so */
	v = readl(ana + 0x4c);
	writel(v & 0xfefbefbe, ana + 0x4c);
	v = readl(ana + 0x50);
	writel(v & 0xfefbefbe, ana + 0x50);

	for (r = 0x00; r <= 0x10; r += 4)
		writel(readl(ana + r) | 0x8, ana + r);

	writel(readl(ana + 0x24) | 0x1, ana + 0x24);
	udelay(30);
	writel(readl(ana + 0x20) | 0x3, ana + 0x20);
	udelay(1);

	for (r = 0x00; r <= 0x10; r += 4)
		writel(readl(ana + r) | 0x1, ana + r);

	writel(readl(cam->seninf + sen_off + 0x3d8) | 0x1f,
	       cam->seninf + sen_off + 0x3d8);
	writel(readl(cam->seninf + sen_off + 0x338) | 0x1,
	       cam->seninf + sen_off + 0x338);
	writel(0x1541, cam->seninf + sen_off + 0x33c);
	writel(readl(cam->seninf + sen_off + 0x338) | 0x4,
	       cam->seninf + sen_off + 0x338);
	msleep(5);

	writel(readl(cam->seninf + sen_off + 0x338) & ~0x1,
	       cam->seninf + sen_off + 0x338);
	writel(readl(cam->seninf + sen_off + 0x3d8) & ~0x1f,
	       cam->seninf + sen_off + 0x3d8);

	/* SRC_SEL=0 (CSI2), N-lane enable, settle=10, VC0 enable */
	writel(0x00000001, cam->seninf + sen_off + 0x100);
	writel(0x00002d30 | lane_mask, cam->seninf + sen_off + 0x360);
	writel(0x000a0000, cam->seninf + sen_off + 0x364);
	writel(0x0000000f, cam->seninf + sen_off + 0x368);
	writel(0x018861e1, cam->seninf + sen_off + 0x3a0);
	writel(0x00000000, cam->seninf + sen_off + 0x3dc);
	writel(0x00000001, cam->seninf + sen_off + 0x3e4);
}

static void mt8163_cam_isp_stop_locked(struct mt8163_cam *cam)
{
	writel(0, cam->isp + TG1_VF_CON);
	writel(0, cam->isp + CAM_CTL_DMA_EN);
	writel(0, cam->isp + CAM_CTL_EN1);
	writel(0, cam->isp + CAM_CTL_INT_EN);
}

static void mt8163_cam_arm_buf_locked(struct mt8163_cam_port *port,
				      struct mt8163_cam_buf *buf)
{
	struct mt8163_cam *cam = port->cam;
	u32 width = port->pix.width;
	u32 height = port->pix.height;
	u32 stride = port->pix.bytesperline;
	u32 top_mux = (port->id == 0) ? 0x00003210 : 0x00003201;
	int i;

	port->active_buf = buf;

	/* Soft/hard reset ISP so IMGO arms cleanly on every frame */
	writel(ISP_SW_RST_TRIG, cam->isp + CAM_CTL_SW_CTL);
	for (i = 0; i < 100; i++) {
		if (readl(cam->isp + CAM_CTL_SW_CTL) & ISP_SW_RST_STATUS)
			break;
		udelay(5);
	}
	writel(ISP_HW_RST, cam->isp + CAM_CTL_SW_CTL);
	writel(0, cam->isp + CAM_CTL_SW_CTL);

	/* Ungate ISP internal clocks */
	writel(0x00000080, cam->isp + CAM_CTL_TCM_EN);
	writel(0x0001ffff, cam->isp + CAM_CTL_CLK_EN);

	/* Route selected SENINF -> SENINF1_MUX -> TG1 */
	writel(0x00000001, cam->seninf + SENINF1_CTRL);
	writel(0x00000001, cam->seninf + SENINF2_CTRL);
	writel(0x9eff0080, cam->seninf + SENINF1_MUX_CTRL);
	writel(top_mux, cam->seninf + SENINF_TOP_MUX_CTRL);

	/* Program IMGO DMA for 16-bit unpacked 10-bit Bayer */
	writel(0, cam->isp + IMGO_FBC);
	writel(0x00000001, cam->isp + CAM_CTL_FMT_SEL);
	writel((u32)buf->dma_addr, cam->isp + IMGO_BASE_ADDR);
	writel(0, cam->isp + IMGO_OFST_ADDR);
	writel(stride - 1, cam->isp + IMGO_XSIZE);
	writel(height - 1, cam->isp + IMGO_YSIZE);
	writel(0x00090000 | (stride & 0x3fff), cam->isp + IMGO_STRIDE);
	writel(0x08000080, cam->isp + IMGO_CON);
	writel(0x00400040, cam->isp + IMGO_CON2);
	writel(0, cam->isp + IMGO_CROP);

	/* Program TG1 grab window */
	writel(width << 16, cam->isp + TG1_SEN_GRAB_PXL);
	writel(height << 16, cam->isp + TG1_SEN_GRAB_LIN);
	writel(0x00000005, cam->isp + TG1_SEN_MODE);

	/* Clear stale read-to-clear interrupt status and arm PASS1_TG1_DON */
	(void)readl(cam->isp + CAM_CTL_INT_STATUS);
	(void)readl(cam->isp + CAM_CTL_DMA_INT);
	writel(ISP_INT_PASS1_TG1_DON, cam->isp + CAM_CTL_INT_EN);

	/* Start IMGO DMA + TG1/PAK + VF */
	writel(0x00000001, cam->isp + CAM_CTL_DMA_EN);
	writel(0x00001001, cam->isp + CAM_CTL_EN1);
	writel(0x00001001, cam->isp + TG1_VF_CON);
}

static irqreturn_t mt8163_cam_irq(int irq, void *dev_id)
{
	struct mt8163_cam *cam = dev_id;
	struct mt8163_cam_port *port;
	struct mt8163_cam_buf *done_buf = NULL, *next_buf = NULL;
	unsigned long flags;
	u32 int_st;

	int_st = readl(cam->isp + CAM_CTL_INT_STATUS);
	(void)readl(cam->isp + CAM_CTL_DMA_INT);
	if (!int_st)
		return IRQ_NONE;

	spin_lock_irqsave(&cam->irq_lock, flags);
	port = cam->active_port;
	if (port && port->streaming && (int_st & ISP_INT_PASS1_TG1_DON)) {
		mt8163_cam_isp_stop_locked(cam);
		done_buf = port->active_buf;
		port->active_buf = NULL;

		if (done_buf) {
			done_buf->vb.vb2_buf.timestamp = ktime_get_ns();
			done_buf->vb.sequence = port->sequence++;
			done_buf->vb.field = V4L2_FIELD_NONE;
			vb2_set_plane_payload(&done_buf->vb.vb2_buf, 0,
					      port->pix.sizeimage);
		}

		if (!list_empty(&port->queued_bufs)) {
			next_buf = list_first_entry(&port->queued_bufs,
						    struct mt8163_cam_buf,
						    list);
			list_del(&next_buf->list);
			mt8163_cam_arm_buf_locked(port, next_buf);
		}
	}
	spin_unlock_irqrestore(&cam->irq_lock, flags);

	if (done_buf)
		vb2_buffer_done(&done_buf->vb.vb2_buf, VB2_BUF_STATE_DONE);

	return IRQ_HANDLED;
}

/* ---------- Format helpers ---------- */

static u32 mt8163_mbus_to_pixfmt(u32 code)
{
	switch (code) {
	case MEDIA_BUS_FMT_SRGGB10_1X10:
		return V4L2_PIX_FMT_SRGGB10;
	case MEDIA_BUS_FMT_SGRBG10_1X10:
		return V4L2_PIX_FMT_SGRBG10;
	case MEDIA_BUS_FMT_SGBRG10_1X10:
		return V4L2_PIX_FMT_SGBRG10;
	case MEDIA_BUS_FMT_SBGGR10_1X10:
	default:
		return V4L2_PIX_FMT_SBGGR10;
	}
}

static void mt8163_fill_pixfmt(struct v4l2_pix_format *pix, u32 width,
			       u32 height, u32 pixfmt)
{
	pix->width = width;
	pix->height = height;
	pix->pixelformat = pixfmt;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = width * 2;
	pix->sizeimage = pix->bytesperline * height;
	pix->colorspace = V4L2_COLORSPACE_RAW;
	pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	pix->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	pix->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int mt8163_port_try_fmt(struct mt8163_cam_port *port,
			       struct v4l2_pix_format *pix, u32 *out_code)
{
	struct v4l2_subdev_format sd_fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = 0,
	};
	int ret;

	sd_fmt.format.width = pix->width;
	sd_fmt.format.height = pix->height;
	sd_fmt.format.code = port->mbus_code ? port->mbus_code
					     : MEDIA_BUS_FMT_SBGGR10_1X10;
	sd_fmt.format.field = V4L2_FIELD_NONE;

	ret = v4l2_subdev_call_state_try(port->sd, pad, set_fmt, &sd_fmt);
	if (ret)
		return ret;

	mt8163_fill_pixfmt(pix, sd_fmt.format.width, sd_fmt.format.height,
			   mt8163_mbus_to_pixfmt(sd_fmt.format.code));
	if (out_code)
		*out_code = sd_fmt.format.code;
	return 0;
}

/* ---------- vb2_ops ---------- */

static int mt8163_vb2_queue_setup(struct vb2_queue *q,
				  unsigned int *nbuffers,
				  unsigned int *nplanes,
				  unsigned int sizes[],
				  struct device *alloc_devs[])
{
	struct mt8163_cam_port *port = vb2_get_drv_priv(q);

	if (*nplanes)
		return sizes[0] < port->pix.sizeimage ? -EINVAL : 0;

	*nplanes = 1;
	sizes[0] = port->pix.sizeimage;
	return 0;
}

static int mt8163_vb2_buf_prepare(struct vb2_buffer *vb)
{
	struct mt8163_cam_port *port = vb2_get_drv_priv(vb->vb2_queue);
	struct mt8163_cam_buf *buf =
		container_of(to_vb2_v4l2_buffer(vb), struct mt8163_cam_buf, vb);

	if (vb2_plane_size(vb, 0) < port->pix.sizeimage)
		return -EINVAL;

	buf->dma_addr = vb2_dma_contig_plane_dma_addr(vb, 0);
	vb2_set_plane_payload(vb, 0, port->pix.sizeimage);
	return 0;
}

static void mt8163_vb2_buf_finish(struct vb2_buffer *vb)
{
	struct mt8163_cam_port *port = vb2_get_drv_priv(vb->vb2_queue);
	u64 *p;
	size_t n, i;

	if (vb->state != VB2_BUF_STATE_DONE)
		return;

	/*
	 * MT8163 IMGO FMT_SEL=1 writes low 8 bits in byte 0 and high 2 bits
	 * in byte 1 [1:0], with packed metadata in byte 1 [7:2].  Mask to
	 * standard 10-bit little-endian (0..1023) for V4L2_PIX_FMT_S*10.
	 */
	p = vb2_plane_vaddr(vb, 0);
	if (!p)
		return;
	n = port->pix.sizeimage / sizeof(u64);
	for (i = 0; i < n; i++)
		p[i] &= 0x03ff03ff03ff03ffULL;
}

static void mt8163_vb2_buf_queue(struct vb2_buffer *vb)
{
	struct mt8163_cam_port *port = vb2_get_drv_priv(vb->vb2_queue);
	struct mt8163_cam *cam = port->cam;
	struct mt8163_cam_buf *buf =
		container_of(to_vb2_v4l2_buffer(vb), struct mt8163_cam_buf, vb);
	unsigned long flags;

	spin_lock_irqsave(&cam->irq_lock, flags);
	if (port->streaming && !port->active_buf)
		mt8163_cam_arm_buf_locked(port, buf);
	else
		list_add_tail(&buf->list, &port->queued_bufs);
	spin_unlock_irqrestore(&cam->irq_lock, flags);
}

static void mt8163_return_all_bufs(struct mt8163_cam_port *port,
				   enum vb2_buffer_state state)
{
	struct mt8163_cam *cam = port->cam;
	struct mt8163_cam_buf *buf, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&cam->irq_lock, flags);
	if (port->active_buf) {
		vb2_buffer_done(&port->active_buf->vb.vb2_buf, state);
		port->active_buf = NULL;
	}
	list_for_each_entry_safe(buf, tmp, &port->queued_bufs, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	spin_unlock_irqrestore(&cam->irq_lock, flags);
}

static int mt8163_vb2_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct mt8163_cam_port *port = vb2_get_drv_priv(q);
	struct mt8163_cam *cam = port->cam;
	struct mt8163_cam_buf *first = NULL;
	unsigned long flags;
	int ret;

	mutex_lock(&cam->hw_lock);
	if (cam->active_port && cam->active_port != port) {
		mutex_unlock(&cam->hw_lock);
		mt8163_return_all_bufs(port, VB2_BUF_STATE_QUEUED);
		return -EBUSY;
	}
	cam->active_port = port;
	mutex_unlock(&cam->hw_lock);

	ret = pm_runtime_resume_and_get(cam->dev);
	if (ret)
		goto err_release_port;

	ret = clk_prepare_enable(cam->clk_cam_mdp);
	if (ret)
		goto err_pm;

	/* Init CSI/SENINF before enabling sensor streaming */
	mt8163_cam_init_csi(cam, port->id, port->lanes);

	ret = v4l2_subdev_call(port->sd, video, s_stream, 1);
	if (ret) {
		dev_err(cam->dev, "port%u s_stream(1) failed: %d\n",
			port->id, ret);
		goto err_clk;
	}

	port->sequence = 0;

	spin_lock_irqsave(&cam->irq_lock, flags);
	port->streaming = true;
	if (!list_empty(&port->queued_bufs)) {
		first = list_first_entry(&port->queued_bufs,
					 struct mt8163_cam_buf, list);
		list_del(&first->list);
		mt8163_cam_arm_buf_locked(port, first);
	}
	spin_unlock_irqrestore(&cam->irq_lock, flags);

	return 0;

err_clk:
	clk_disable_unprepare(cam->clk_cam_mdp);
err_pm:
	pm_runtime_put(cam->dev);
err_release_port:
	mutex_lock(&cam->hw_lock);
	if (cam->active_port == port)
		cam->active_port = NULL;
	mutex_unlock(&cam->hw_lock);
	mt8163_return_all_bufs(port, VB2_BUF_STATE_QUEUED);
	return ret;
}

static void mt8163_vb2_stop_streaming(struct vb2_queue *q)
{
	struct mt8163_cam_port *port = vb2_get_drv_priv(q);
	struct mt8163_cam *cam = port->cam;
	unsigned long flags;

	spin_lock_irqsave(&cam->irq_lock, flags);
	port->streaming = false;
	mt8163_cam_isp_stop_locked(cam);
	spin_unlock_irqrestore(&cam->irq_lock, flags);

	synchronize_irq(cam->irq);

	v4l2_subdev_call(port->sd, video, s_stream, 0);
	clk_disable_unprepare(cam->clk_cam_mdp);
	pm_runtime_put(cam->dev);

	mt8163_return_all_bufs(port, VB2_BUF_STATE_ERROR);

	mutex_lock(&cam->hw_lock);
	if (cam->active_port == port)
		cam->active_port = NULL;
	mutex_unlock(&cam->hw_lock);
}

static const struct vb2_ops mt8163_vb2_ops = {
	.queue_setup = mt8163_vb2_queue_setup,
	.buf_prepare = mt8163_vb2_buf_prepare,
	.buf_finish = mt8163_vb2_buf_finish,
	.buf_queue = mt8163_vb2_buf_queue,
	.start_streaming = mt8163_vb2_start_streaming,
	.stop_streaming = mt8163_vb2_stop_streaming,
};

/* ---------- v4l2_ioctl_ops ---------- */

static int mt8163_vidioc_querycap(struct file *file, void *priv,
				  struct v4l2_capability *cap)
{
	struct mt8163_cam_port *port = video_drvdata(file);

	strscpy(cap->driver, "mt8163-cam", sizeof(cap->driver));
	snprintf(cap->card, sizeof(cap->card), "mt8163-cam-%s", port->sd->name);
	strscpy(cap->bus_info, "platform:mt8163-cam", sizeof(cap->bus_info));
	return 0;
}

static int mt8163_vidioc_enum_fmt(struct file *file, void *priv,
				  struct v4l2_fmtdesc *f)
{
	struct mt8163_cam_port *port = video_drvdata(file);

	if (f->index > 0)
		return -EINVAL;
	f->pixelformat = port->pix.pixelformat;
	return 0;
}

static int mt8163_vidioc_enum_framesizes(struct file *file, void *priv,
					 struct v4l2_frmsizeenum *fsize)
{
	struct mt8163_cam_port *port = video_drvdata(file);
	struct v4l2_subdev_frame_size_enum fse = {
		.index = fsize->index,
		.pad = 0,
		.code = port->mbus_code,
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
	};
	struct v4l2_subdev_state *sd_state;
	int ret;

	if (fsize->pixel_format != port->pix.pixelformat)
		return -EINVAL;

	sd_state = v4l2_subdev_get_locked_active_state(port->sd);
	ret = v4l2_subdev_call(port->sd, pad, enum_frame_size, sd_state, &fse);
	if (sd_state)
		v4l2_subdev_unlock_state(sd_state);
	if (ret)
		return ret;

	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = fse.max_width;
	fsize->discrete.height = fse.max_height;
	return 0;
}

static int mt8163_vidioc_g_fmt(struct file *file, void *priv,
			       struct v4l2_format *f)
{
	struct mt8163_cam_port *port = video_drvdata(file);

	f->fmt.pix = port->pix;
	return 0;
}

static int mt8163_vidioc_try_fmt(struct file *file, void *priv,
				 struct v4l2_format *f)
{
	struct mt8163_cam_port *port = video_drvdata(file);

	return mt8163_port_try_fmt(port, &f->fmt.pix, NULL);
}

static int mt8163_vidioc_s_fmt(struct file *file, void *priv,
			       struct v4l2_format *f)
{
	struct mt8163_cam_port *port = video_drvdata(file);
	struct v4l2_subdev_format sd_fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = 0,
	};
	struct v4l2_subdev_state *sd_state;
	u32 code = port->mbus_code;
	int ret;

	if (vb2_is_busy(&port->vb2_q))
		return -EBUSY;

	ret = mt8163_port_try_fmt(port, &f->fmt.pix, &code);
	if (ret)
		return ret;

	sd_fmt.format.width = f->fmt.pix.width;
	sd_fmt.format.height = f->fmt.pix.height;
	sd_fmt.format.code = code;
	sd_fmt.format.field = V4L2_FIELD_NONE;

	sd_state = v4l2_subdev_get_locked_active_state(port->sd);
	ret = v4l2_subdev_call(port->sd, pad, set_fmt, sd_state, &sd_fmt);
	if (sd_state)
		v4l2_subdev_unlock_state(sd_state);
	if (ret)
		return ret;

	port->mbus_code = sd_fmt.format.code;
	mt8163_fill_pixfmt(&port->pix, sd_fmt.format.width,
			   sd_fmt.format.height,
			   mt8163_mbus_to_pixfmt(sd_fmt.format.code));
	f->fmt.pix = port->pix;
	return 0;
}

static int mt8163_vidioc_enum_input(struct file *file, void *priv,
				    struct v4l2_input *inp)
{
	struct mt8163_cam_port *port = video_drvdata(file);

	if (inp->index > 0)
		return -EINVAL;
	inp->type = V4L2_INPUT_TYPE_CAMERA;
	snprintf(inp->name, sizeof(inp->name), "CSI%u (%s)",
		 port->id, port->sd->name);
	return 0;
}

static int mt8163_vidioc_g_input(struct file *file, void *priv,
				 unsigned int *i)
{
	*i = 0;
	return 0;
}

static int mt8163_vidioc_s_input(struct file *file, void *priv,
				 unsigned int i)
{
	return i == 0 ? 0 : -EINVAL;
}

static const struct v4l2_ioctl_ops mt8163_ioctl_ops = {
	.vidioc_querycap = mt8163_vidioc_querycap,
	.vidioc_enum_fmt_vid_cap = mt8163_vidioc_enum_fmt,
	.vidioc_enum_framesizes = mt8163_vidioc_enum_framesizes,
	.vidioc_g_fmt_vid_cap = mt8163_vidioc_g_fmt,
	.vidioc_try_fmt_vid_cap = mt8163_vidioc_try_fmt,
	.vidioc_s_fmt_vid_cap = mt8163_vidioc_s_fmt,
	.vidioc_enum_input = mt8163_vidioc_enum_input,
	.vidioc_g_input = mt8163_vidioc_g_input,
	.vidioc_s_input = mt8163_vidioc_s_input,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
};

static const struct v4l2_file_operations mt8163_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

/* ---------- v4l2_async_notifier ---------- */

static int mt8163_cam_async_bound(struct v4l2_async_notifier *notifier,
				  struct v4l2_subdev *sd,
				  struct v4l2_async_connection *asc)
{
	struct mt8163_cam *cam = container_of(notifier, struct mt8163_cam,
					      notifier);
	struct mt8163_cam_asc *cam_asc =
		container_of(asc, struct mt8163_cam_asc, asc);
	struct mt8163_cam_port *port = cam_asc->port;
	struct v4l2_subdev_format sd_fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = 0,
	};
	struct v4l2_subdev_state *sd_state;
	struct vb2_queue *q;
	struct video_device *vdev;
	int src_pad, ret;

	if (!port)
		return -ENODEV;

	port->sd = sd;

	/* Query initial active format from sensor */
	sd_state = v4l2_subdev_get_locked_active_state(sd);
	ret = v4l2_subdev_call(sd, pad, get_fmt, sd_state, &sd_fmt);
	if (sd_state)
		v4l2_subdev_unlock_state(sd_state);
	if (ret) {
		sd_fmt.format.width = 1296;
		sd_fmt.format.height = 972;
		sd_fmt.format.code = MEDIA_BUS_FMT_SBGGR10_1X10;
	}
	port->mbus_code = sd_fmt.format.code;
	mt8163_fill_pixfmt(&port->pix, sd_fmt.format.width,
			   sd_fmt.format.height,
			   mt8163_mbus_to_pixfmt(sd_fmt.format.code));

	/* Initialize vb2 queue */
	q = &port->vb2_q;
	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_DMABUF | VB2_READ;
	q->drv_priv = port;
	q->buf_struct_size = sizeof(struct mt8163_cam_buf);
	q->ops = &mt8163_vb2_ops;
	q->mem_ops = &vb2_dma_contig_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->min_queued_buffers = 1;
	q->lock = &port->lock;
	q->dev = cam->dev;

	ret = vb2_queue_init(q);
	if (ret)
		return ret;

	/* Register /dev/video* for this sensor */
	vdev = &port->vdev;
	snprintf(vdev->name, sizeof(vdev->name), "mt8163-csi%u-%s",
		 port->id, sd->name);
	vdev->v4l2_dev = &cam->v4l2_dev;
	vdev->fops = &mt8163_fops;
	vdev->ioctl_ops = &mt8163_ioctl_ops;
	vdev->release = video_device_release_empty;
	vdev->queue = q;
	vdev->lock = &port->lock;
	vdev->ctrl_handler = sd->ctrl_handler;
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING |
			    V4L2_CAP_READWRITE;
	video_set_drvdata(vdev, port);

	port->pad.flags = MEDIA_PAD_FL_SINK;
	ret = media_entity_pads_init(&vdev->entity, 1, &port->pad);
	if (ret)
		return ret;

	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		media_entity_cleanup(&vdev->entity);
		return ret;
	}

	src_pad = media_entity_get_fwnode_pad(&sd->entity, sd->fwnode,
					      MEDIA_PAD_FL_SOURCE);
	if (src_pad < 0)
		src_pad = 0;

	ret = media_create_pad_link(&sd->entity, src_pad, &vdev->entity, 0,
				    MEDIA_LNK_FL_ENABLED |
				    MEDIA_LNK_FL_IMMUTABLE);
	if (ret) {
		video_unregister_device(vdev);
		media_entity_cleanup(&vdev->entity);
		return ret;
	}

	dev_info(cam->dev, "bound %s on CSI%u (%u lanes) -> /dev/%s (%ux%u)\n",
		 sd->name, port->id, port->lanes,
		 video_device_node_name(vdev),
		 port->pix.width, port->pix.height);
	return 0;
}

static void mt8163_cam_async_unbind(struct v4l2_async_notifier *notifier,
				    struct v4l2_subdev *sd,
				    struct v4l2_async_connection *asc)
{
	struct mt8163_cam *cam = container_of(notifier, struct mt8163_cam,
					      notifier);
	int i;

	for (i = 0; i < MT8163_CAM_MAX_PORTS; i++) {
		if (cam->ports[i].sd == sd) {
			video_unregister_device(&cam->ports[i].vdev);
			media_entity_cleanup(&cam->ports[i].vdev.entity);
			cam->ports[i].sd = NULL;
			break;
		}
	}
}

static int mt8163_cam_async_complete(struct v4l2_async_notifier *notifier)
{
	struct mt8163_cam *cam = container_of(notifier, struct mt8163_cam,
					      notifier);
	int ret;

	ret = v4l2_device_register_subdev_nodes(&cam->v4l2_dev);
	if (ret)
		return ret;

	if (!cam->mdev_registered) {
		ret = media_device_register(&cam->mdev);
		if (ret)
			return ret;
		cam->mdev_registered = true;
	}

	return 0;
}

static const struct v4l2_async_notifier_operations mt8163_cam_async_ops = {
	.bound = mt8163_cam_async_bound,
	.unbind = mt8163_cam_async_unbind,
	.complete = mt8163_cam_async_complete,
};

/* ---------- Platform driver ---------- */

static int mt8163_cam_parse_ports(struct mt8163_cam *cam)
{
	struct fwnode_handle *ep = NULL;
	int found = 0;

	fwnode_graph_for_each_endpoint(dev_fwnode(cam->dev), ep) {
		struct v4l2_fwnode_endpoint vep = {
			.bus_type = V4L2_MBUS_CSI2_DPHY,
		};
		struct mt8163_cam_asc *cam_asc;
		struct mt8163_cam_port *port;
		int ret;

		ret = v4l2_fwnode_endpoint_parse(ep, &vep);
		if (ret || vep.base.port >= MT8163_CAM_MAX_PORTS)
			continue;

		port = &cam->ports[vep.base.port];
		port->cam = cam;
		port->id = vep.base.port;
		port->lanes = vep.bus.mipi_csi2.num_data_lanes ?: 1;
		mutex_init(&port->lock);
		INIT_LIST_HEAD(&port->queued_bufs);

		cam_asc = v4l2_async_nf_add_fwnode_remote(&cam->notifier, ep,
							  struct mt8163_cam_asc);
		if (IS_ERR(cam_asc)) {
			fwnode_handle_put(ep);
			return PTR_ERR(cam_asc);
		}
		cam_asc->port = port;
		found++;
	}

	return found;
}

static int mt8163_cam_probe(struct platform_device *pdev)
{
	struct clk_init_data clk_init = {};
	struct mt8163_cam *cam;
	int ret, nports;

	cam = devm_kzalloc(&pdev->dev, sizeof(*cam), GFP_KERNEL);
	if (!cam)
		return -ENOMEM;

	cam->dev = &pdev->dev;
	mutex_init(&cam->mclk_lock);
	mutex_init(&cam->hw_lock);
	spin_lock_init(&cam->irq_lock);

	cam->isp = devm_platform_ioremap_resource_byname(pdev, "isp");
	if (IS_ERR(cam->isp))
		return PTR_ERR(cam->isp);
	cam->seninf = devm_platform_ioremap_resource_byname(pdev, "seninf");
	if (IS_ERR(cam->seninf))
		return PTR_ERR(cam->seninf);
	cam->imgsys = devm_platform_ioremap_resource_byname(pdev, "imgsys");
	if (IS_ERR(cam->imgsys))
		return PTR_ERR(cam->imgsys);
	cam->larb2 = devm_platform_ioremap_resource_byname(pdev, "larb2");
	if (IS_ERR(cam->larb2))
		return PTR_ERR(cam->larb2);
	cam->csi0 = devm_platform_ioremap_resource_byname(pdev, "csi0");
	if (IS_ERR(cam->csi0))
		return PTR_ERR(cam->csi0);
	cam->csi1 = devm_platform_ioremap_resource_byname(pdev, "csi1");
	if (IS_ERR(cam->csi1))
		return PTR_ERR(cam->csi1);

	cam->topckgen = syscon_regmap_lookup_by_phandle(pdev->dev.of_node,
							"mediatek,topckgen");
	if (IS_ERR(cam->topckgen))
		return PTR_ERR(cam->topckgen);

	cam->clk_cam_mdp = devm_clk_get(&pdev->dev, "cam_mdp");
	if (IS_ERR(cam->clk_cam_mdp))
		return PTR_ERR(cam->clk_cam_mdp);
	cam->clk_univpll_d26 = devm_clk_get(&pdev->dev, "univpll_d26");
	if (IS_ERR(cam->clk_univpll_d26))
		return PTR_ERR(cam->clk_univpll_d26);

	cam->irq = platform_get_irq(pdev, 0);
	if (cam->irq < 0)
		return cam->irq;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/*
	 * Enable runtime PM before registering cmmclk so CCF automatically
	 * powers on the ISP domain around cmmclk prepare/unprepare without
	 * lock-ordering hazards against clk_prepare_lock.
	 */
	ret = devm_pm_runtime_enable(&pdev->dev);
	if (ret)
		return ret;

	/* Register 24 MHz CMMCLK provider before sensor subdevs probe */
	clk_init.name = "cmmclk";
	clk_init.ops = &mt8163_cmmclk_ops;
	cam->mclk_hw.init = &clk_init;
	ret = devm_clk_hw_register(&pdev->dev, &cam->mclk_hw);
	if (ret)
		return ret;
	ret = devm_of_clk_add_hw_provider(&pdev->dev, of_clk_hw_simple_get,
					  &cam->mclk_hw);
	if (ret)
		return ret;

	ret = devm_request_irq(&pdev->dev, cam->irq, mt8163_cam_irq, 0,
			       dev_name(&pdev->dev), cam);
	if (ret)
		return ret;

	cam->mdev.dev = &pdev->dev;
	strscpy(cam->mdev.model, "mt8163-cam", sizeof(cam->mdev.model));
	strscpy(cam->mdev.bus_info, "platform:mt8163-cam",
		sizeof(cam->mdev.bus_info));
	media_device_init(&cam->mdev);
	cam->v4l2_dev.mdev = &cam->mdev;

	ret = v4l2_device_register(&pdev->dev, &cam->v4l2_dev);
	if (ret) {
		media_device_cleanup(&cam->mdev);
		return ret;
	}

	v4l2_async_nf_init(&cam->notifier, &cam->v4l2_dev);
	cam->notifier.ops = &mt8163_cam_async_ops;

	nports = mt8163_cam_parse_ports(cam);
	if (nports < 0) {
		ret = nports;
		goto err_nf;
	}

	ret = v4l2_async_nf_register(&cam->notifier);
	if (ret)
		goto err_nf;

	platform_set_drvdata(pdev, cam);
	dev_info(&pdev->dev, "mt8163 V4L2 camera ready (irq=%d, ports=%d)\n",
		 cam->irq, nports);
	return 0;

err_nf:
	v4l2_async_nf_cleanup(&cam->notifier);
	v4l2_device_unregister(&cam->v4l2_dev);
	media_device_cleanup(&cam->mdev);
	return ret;
}

static void mt8163_cam_remove(struct platform_device *pdev)
{
	struct mt8163_cam *cam = platform_get_drvdata(pdev);

	v4l2_async_nf_unregister(&cam->notifier);
	v4l2_async_nf_cleanup(&cam->notifier);
	if (cam->mdev_registered)
		media_device_unregister(&cam->mdev);
	v4l2_device_unregister(&cam->v4l2_dev);
	media_device_cleanup(&cam->mdev);
}

static const struct of_device_id mt8163_cam_of_match[] = {
	{ .compatible = "mediatek,mt8163-cam" },
	{}
};
MODULE_DEVICE_TABLE(of, mt8163_cam_of_match);

static struct platform_driver mt8163_cam_driver = {
	.probe = mt8163_cam_probe,
	.remove = mt8163_cam_remove,
	.driver = {
		.name = "mt8163-cam",
		.of_match_table = mt8163_cam_of_match,
	},
};
module_platform_driver(mt8163_cam_driver);

MODULE_DESCRIPTION("MediaTek MT8163 V4L2 camera capture driver");
MODULE_LICENSE("GPL");
