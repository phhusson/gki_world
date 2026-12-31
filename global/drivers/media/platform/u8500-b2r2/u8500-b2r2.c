// SPDX-License-Identifier: GPL-2.0-only
/*
 * V4L2 memory-to-memory driver for the ST-Ericsson DB8500 B2R2 2D blitter.
 *
 * Primarily converts ST-Ericsson YUV420MB (8x16 luma / 4x8 interleaved UV
 * macroblock layout produced by the SVA H.264/MPEG4/VC-1 decoder) and linear
 * NV12/NV21/YUYV/UYVY/RGB formats into MCDE-scannable RGB or YUV422 formats,
 * with hardware 2D scaling via B2R2 AQ1 linked-list nodes.
 */

#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "u8500_b2r2_kapi.h"

#define B2R2_NAME		"u8500-b2r2"

/* ST-Ericsson YUV420MB (8x16 Y strips + 4x8 interleaved UV strips) */
#ifndef V4L2_PIX_FMT_YUV420MB
#define V4L2_PIX_FMT_YUV420MB	v4l2_fourcc('S', 'T', '1', '2')
#endif

struct b2r2_buf_phys {
	u32 index;
	u32 phys_addr;
};
#define VIDIOC_B2R2_GET_OUT_PHYS	_IOWR('B', 1, struct b2r2_buf_phys)

#define B2R2_MIN_WIDTH		16
#define B2R2_MIN_HEIGHT		16
#define B2R2_MAX_WIDTH		1920
#define B2R2_MAX_HEIGHT		1920
#define B2R2_STRIP_WIDTH	128
#define B2R2_MAX_NODES		32
#define B2R2_JOB_TIMEOUT_MS	500

/* B2R2 MMIO register offsets (base 0x80130000, 4 KiB) */
#define BLT_CTL			0x0a00
#define BLT_ITS			0x0a04
#define BLT_STA1		0x0a08
#define BLT_AQ1_CTL		0x0a60
#define BLT_AQ1_IP		0x0a64
#define BLT_AQ1_LNA		0x0a68
#define BLT_AQ1_STA		0x0a6c
#define BLT_ITM0		0x0ad0
#define BLT_ITM1		0x0ad4
#define BLT_ITM2		0x0ad8
#define BLT_ITM3		0x0adc
#define PLUGS1_OP2		0x0b04
#define PLUGS1_CHZ		0x0b08
#define PLUGS1_MSZ		0x0b0c
#define PLUGS1_PGZ		0x0b10
#define PLUGS2_OP2		0x0b24
#define PLUGS2_CHZ		0x0b28
#define PLUGS2_MSZ		0x0b2c
#define PLUGS2_PGZ		0x0b30
#define PLUGS3_OP2		0x0b44
#define PLUGS3_CHZ		0x0b48
#define PLUGS3_MSZ		0x0b4c
#define PLUGS3_PGZ		0x0b50
#define PLUGT_OP2		0x0b84
#define PLUGT_CHZ		0x0b88
#define PLUGT_MSZ		0x0b8c
#define PLUGT_PGZ		0x0b90

/* Control / IRQ bits */
#define BLT_CTL_SOFT_RESET	BIT(31)
#define BLT_STA1_IDLE		BIT(0)
#define BLT_ITS_AQ1_LNA_REACHED	BIT(12)
#define BLT_ITS_MASK		0x8ffff0ffU
#define BLT_AQ_EN		BIT(31)
#define BLT_AQ_PRIOR_3		3U

/* Bus plug settings (match stock xperiago_defconfig: 64B op, 128B ch/mg, 256B pg) */
#define B2R2_PLUG_OP_64		6U
#define B2R2_PLUG_CH_32		7U
#define B2R2_PLUG_MG_32		7U
#define B2R2_PLUG_PG_256	2U

/* Native pixel format codes (shifted into bits 20:16 of *TY) */
#define B2R2_FMT_SHIFT		16
#define B2R2_NATIVE_RGB565	(0x00U << B2R2_FMT_SHIFT)
#define B2R2_NATIVE_RGB888	(0x01U << B2R2_FMT_SHIFT)
#define B2R2_NATIVE_ARGB8888	(0x05U << B2R2_FMT_SHIFT)
#define B2R2_NATIVE_YCBCR42X_MBN (0x0eU << B2R2_FMT_SHIFT)
#define B2R2_NATIVE_YCBCR422R	(0x12U << B2R2_FMT_SHIFT)
#define B2R2_NATIVE_YCBCR42X_R2B (0x16U << B2R2_FMT_SHIFT)

/* *TY register flags */
#define B2R2_TY_ALPHA_RANGE_255	BIT(21)
#define B2R2_TY_HSO_L2R		0U
#define B2R2_TY_VSO_T2B		0U
#define B2R2_TY_BIG_ENDIAN	BIT(30)

/*
 * CIC bits: on DB8500 B2R2 silicon, BIT(k) enables GROUP_k and the node
 * loader reads only the enabled groups sequentially (packed) from node+0x20.
 */
#define B2R2_CIC_COLOR_FILL	BIT(2)
#define B2R2_CIC_SOURCE_1	BIT(3)
#define B2R2_CIC_SOURCE_2	BIT(4)
#define B2R2_CIC_SOURCE_3	BIT(5)
#define B2R2_CIC_FILTER_CONTROL	BIT(8)
#define B2R2_CIC_RESIZE_CHROMA	BIT(9)
#define B2R2_CIC_RESIZE_LUMA	BIT(10)
#define B2R2_CIC_IVMX		BIT(15)

/* INS bits */
#define B2R2_INS_S1_DIRECT_COPY	(4U << 0)
#define B2R2_INS_S2_FETCH	(1U << 3)
#define B2R2_INS_S3_FETCH	(1U << 5)
#define B2R2_INS_IVMX_EN	BIT(6)
#define B2R2_INS_RESCALE2D_EN	BIT(8)

/* ACK modes */
#define B2R2_ACK_BYPASS_S2_S3	7U

/* FCTL bits */
#define B2R2_FCTL_HF2D_FLT	BIT(0)
#define B2R2_FCTL_HF2D_RSZ	BIT(2)
#define B2R2_FCTL_VF2D_FLT	BIT(4)
#define B2R2_FCTL_VF2D_RSZ	BIT(6)
#define B2R2_FCTL_LUMA_HF2D_FLT	BIT(24)
#define B2R2_FCTL_LUMA_HF2D_RSZ	BIT(25)
#define B2R2_FCTL_LUMA_VF2D_FLT	BIT(28)
#define B2R2_FCTL_LUMA_VF2D_RSZ	BIT(29)

/* Resizer defaults */
#define B2R2_RZI_HNB_REPEAT_3	(3U << 12)
#define B2R2_RZI_VNB_REPEAT_2	(2U << 28)

/* BT.601 standard (limited-range YUV <-> RGB) IVMX matrices */
static const u32 vmx_yuv_to_rgb_601[4] = {
	0x3324a800, 0xe604ab9c, 0x0004a957, 0x32121eeb
};
static const u32 vmx_yvu_to_rgb_601[4] = {
	0x0004a933, 0xf384ab30, 0x40a4a800, 0x32121eeb
};
static const u32 vmx_yuv_to_bgr_601[4] = {
	0x0004a957, 0xe604ab9c, 0x3324a800, 0x2eb21f21
};
static const u32 vmx_yvu_to_bgr_601[4] = {
	0x40a4a800, 0xf384ab30, 0x0004a933, 0x2eb21f21
};
static const u32 vmx_rgb_to_yuv_601[4] = {
	0x0e1e8bee, 0x08420419, 0xfb5ed471, 0x08004080
};
static const u32 vmx_bgr_to_yuv_601[4] = {
	0xfdde8870, 0x03220442, 0x0e3ed7da, 0x08004080
};
static const u32 vmx_rgb_to_bgr[4] = {
	0x00000100, 0x00040000, 0x20000000, 0x00000000
};

/* Bilinear 8-phase filter coefficients from ST-Ericsson b2r2_filters.c */
static const u8 bilinear_h_coeffs[64] = {
	0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xff, 0x08, 0x3e, 0xfb, 0x00, 0x00,
	0x00, 0x00, 0xfb, 0x13, 0x3b, 0xf7, 0x00, 0x00,
	0x00, 0x00, 0xf8, 0x1f, 0x34, 0xf5, 0x00, 0x00,
	0x00, 0x00, 0xf6, 0x2b, 0x2a, 0xf5, 0x00, 0x00,
	0x00, 0x00, 0xf6, 0x35, 0x1e, 0xf7, 0x00, 0x00,
	0x00, 0x00, 0xf9, 0x3c, 0x12, 0xf9, 0x00, 0x00,
	0x00, 0x00, 0xfd, 0x3f, 0x07, 0xfd, 0x00, 0x00,
};

static const u8 bilinear_v_coeffs[40] = {
	0x00, 0x00, 0x40, 0x00, 0x00,
	0x00, 0x09, 0x3d, 0xfa, 0x00,
	0x00, 0x13, 0x39, 0xf4, 0x00,
	0x00, 0x1e, 0x31, 0xf1, 0x00,
	0x00, 0x27, 0x28, 0xf1, 0x00,
	0x00, 0x31, 0x1d, 0xf2, 0x00,
	0x00, 0x38, 0x12, 0xf6, 0x00,
	0x00, 0x3d, 0x07, 0xfc, 0x00,
};

/* Default downscale filter coefficients from ST-Ericsson b2r2_filters.c */
static const u8 downscale_h_coeffs[64] = {
	0x03, 0x06, 0x09, 0x0b, 0x09, 0x0b, 0x09, 0x06,
	0x03, 0x06, 0x09, 0x0b, 0x0c, 0x0a, 0x08, 0x05,
	0x03, 0x06, 0x09, 0x0b, 0x0c, 0x0a, 0x08, 0x05,
	0x04, 0x07, 0x09, 0x0b, 0x0b, 0x0a, 0x08, 0x04,
	0x04, 0x07, 0x0a, 0x0b, 0x0b, 0x0a, 0x07, 0x04,
	0x04, 0x08, 0x0a, 0x0b, 0x0b, 0x09, 0x07, 0x04,
	0x05, 0x08, 0x0a, 0x0b, 0x0c, 0x09, 0x06, 0x03,
	0x05, 0x08, 0x0a, 0x0b, 0x0c, 0x09, 0x06, 0x03,
};

static const u8 downscale_v_coeffs[40] = {
	0x0b, 0x0e, 0x0e, 0x0e, 0x0b,
	0x0b, 0x0e, 0x0f, 0x0d, 0x0b,
	0x0c, 0x0e, 0x0f, 0x0d, 0x0a,
	0x0c, 0x0e, 0x0f, 0x0d, 0x0a,
	0x0d, 0x0f, 0x0e, 0x0d, 0x09,
	0x0d, 0x0f, 0x0f, 0x0c, 0x09,
	0x0e, 0x0f, 0x0e, 0x0c, 0x09,
	0x0e, 0x0f, 0x0f, 0x0c, 0x08,
};

/* Hardware linked-list node (must match struct b2r2_link_list exactly) */
struct b2r2_hw_node {
	/* GROUP0: system */
	u32 nip;
	u32 cic;
	u32 ins;
	u32 ack;
	/* GROUP1: target */
	u32 tba;
	u32 tty;
	u32 txy;
	u32 tsz;
	/* GROUP2: color fill */
	u32 s1cf;
	u32 s2cf;
	/* GROUP3: src1 */
	u32 s1ba;
	u32 s1ty;
	u32 s1xy;
	u32 s1sz;
	/* GROUP4: src2 (chroma or single-buffer src) */
	u32 s2ba;
	u32 s2ty;
	u32 s2xy;
	u32 s2sz;
	/* GROUP5: src3 (luma) */
	u32 s3ba;
	u32 s3ty;
	u32 s3xy;
	u32 s3sz;
	/* GROUP6: clip */
	u32 cwo;
	u32 cws;
	/* GROUP7: clut */
	u32 cco;
	u32 cml;
	/* GROUP8: fctl & plane mask */
	u32 fctl;
	u32 pmk;
	/* GROUP9: chroma (or single-buf) resizer */
	u32 rsf;
	u32 rzi;
	u32 hfp;
	u32 vfp;
	/* GROUP10: luma resizer */
	u32 y_rsf;
	u32 y_rzi;
	u32 y_hfp;
	u32 y_vfp;
	/* GROUP11: flicker filter */
	u32 ff[4];
	/* GROUP12: color key */
	u32 key[2];
	/* GROUP13: xyl */
	u32 xyl[2];
	/* GROUP14: sau */
	u32 sau[2];
	/* GROUP15: ivmx */
	u32 ivmx[4];
	/* GROUP16: ovmx */
	u32 ovmx[4];
	u32 reserved[2];
} __aligned(16);

struct b2r2_fmt {
	u32 fourcc;
	u32 native;
	u8  bpp;	/* average bits per pixel */
	u8  pitch_bpp;	/* bits per pixel for line pitch (Y plane for 4:2:0) */
	u8  types;
#define B2R2_FMT_OUTPUT		BIT(0)
#define B2R2_FMT_CAPTURE	BIT(1)
	bool is_yuv;
	bool is_bgr;
	bool is_vuy;	/* CrCb order (NV21) */
	bool is_420_sp;	/* semi-planar 4:2:0 (NV12/NV21/YUV420MB) */
	bool big_endian;
};

static const struct b2r2_fmt b2r2_formats[] = {
	{
		.fourcc = V4L2_PIX_FMT_YUV420MB,
		.native = B2R2_NATIVE_YCBCR42X_MBN,
		.bpp = 12, .pitch_bpp = 8,
		.types = B2R2_FMT_OUTPUT,
		.is_yuv = true, .is_420_sp = true,
	},
	{
		.fourcc = V4L2_PIX_FMT_NV12,
		.native = B2R2_NATIVE_YCBCR42X_R2B,
		.bpp = 12, .pitch_bpp = 8,
		.types = B2R2_FMT_OUTPUT,
		.is_yuv = true, .is_vuy = true, .is_420_sp = true,
	},
	{
		.fourcc = V4L2_PIX_FMT_NV21,
		.native = B2R2_NATIVE_YCBCR42X_R2B,
		.bpp = 12, .pitch_bpp = 8,
		.types = B2R2_FMT_OUTPUT,
		.is_yuv = true, .is_420_sp = true,
	},
	{
		.fourcc = V4L2_PIX_FMT_UYVY,
		.native = B2R2_NATIVE_YCBCR422R,
		.bpp = 16, .pitch_bpp = 16,
		.types = B2R2_FMT_OUTPUT | B2R2_FMT_CAPTURE,
		.is_yuv = true,
	},
	{
		.fourcc = V4L2_PIX_FMT_VYUY,
		.native = B2R2_NATIVE_YCBCR422R,
		.bpp = 16, .pitch_bpp = 16,
		.types = B2R2_FMT_OUTPUT | B2R2_FMT_CAPTURE,
		.is_yuv = true, .big_endian = true,
	},
	{
		.fourcc = V4L2_PIX_FMT_RGB565,
		.native = B2R2_NATIVE_RGB565,
		.bpp = 16, .pitch_bpp = 16,
		.types = B2R2_FMT_OUTPUT | B2R2_FMT_CAPTURE,
	},
	{
		.fourcc = V4L2_PIX_FMT_XRGB32,
		.native = B2R2_NATIVE_ARGB8888,
		.bpp = 32, .pitch_bpp = 32,
		.types = B2R2_FMT_OUTPUT | B2R2_FMT_CAPTURE,
	},
	{
		.fourcc = V4L2_PIX_FMT_ARGB32,
		.native = B2R2_NATIVE_ARGB8888,
		.bpp = 32, .pitch_bpp = 32,
		.types = B2R2_FMT_OUTPUT | B2R2_FMT_CAPTURE,
	},
	{
		.fourcc = V4L2_PIX_FMT_XBGR32,
		.native = B2R2_NATIVE_ARGB8888,
		.bpp = 32, .pitch_bpp = 32,
		.types = B2R2_FMT_OUTPUT | B2R2_FMT_CAPTURE,
		.is_bgr = true,
	},
	{
		.fourcc = V4L2_PIX_FMT_ABGR32,
		.native = B2R2_NATIVE_ARGB8888,
		.bpp = 32, .pitch_bpp = 32,
		.types = B2R2_FMT_OUTPUT | B2R2_FMT_CAPTURE,
		.is_bgr = true,
	},
	{
		.fourcc = V4L2_PIX_FMT_BGR24,
		.native = B2R2_NATIVE_RGB888,
		.bpp = 24, .pitch_bpp = 24,
		.types = B2R2_FMT_OUTPUT | B2R2_FMT_CAPTURE,
	},
};

struct b2r2_q_data {
	u32 width;
	u32 height;
	u32 bytesperline;
	u32 sizeimage;
	const struct b2r2_fmt *fmt;
};

struct b2r2_dev {
	struct device		*dev;
	void __iomem		*base;
	struct clk		*clk;
	struct regulator	*vsupply;
	int			irq;

	struct v4l2_device	v4l2_dev;
	struct video_device	vdev;
	struct v4l2_m2m_dev	*m2m_dev;
	struct mutex		dev_mutex;
	spinlock_t		irqlock;

	struct b2r2_hw_node	*nodes;
	dma_addr_t		nodes_dma;
	u8			*h_coeffs;
	dma_addr_t		h_coeffs_dma;
	u8			*v_coeffs;
	dma_addr_t		v_coeffs_dma;
	u8			*h_down_coeffs;
	dma_addr_t		h_down_coeffs_dma;
	u8			*v_down_coeffs;
	dma_addr_t		v_down_coeffs_dma;

	struct b2r2_ctx		*curr_ctx;
	struct completion	sync_done;
	bool			sync_active;
	int			sync_err;
	struct delayed_work	timeout_work;
	bool			hw_ready;
	int			open_count;
};

static DEFINE_MUTEX(g_b2r2_lock);
static struct b2r2_dev *g_b2r2;

struct b2r2_ctx {
	struct v4l2_fh		fh;
	struct b2r2_dev		*b2r2;
	struct b2r2_q_data	q_data[2]; /* 0 = OUTPUT (src), 1 = CAPTURE (dst) */
	enum v4l2_colorspace	colorspace;
	u8			xfer_func;
	u8			ycbcr_enc;
	u8			quantization;
	u32			sequence;
};

static inline struct b2r2_ctx *fh_to_ctx(struct v4l2_fh *fh)
{
	return container_of(fh, struct b2r2_ctx, fh);
}

static struct b2r2_q_data *get_q_data(struct b2r2_ctx *ctx,
				      enum v4l2_buf_type type)
{
	return &ctx->q_data[V4L2_TYPE_IS_OUTPUT(type) ? 0 : 1];
}

static const struct b2r2_fmt *find_fmt(u32 fourcc, bool is_output)
{
	u32 flag = is_output ? B2R2_FMT_OUTPUT : B2R2_FMT_CAPTURE;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b2r2_formats); i++) {
		if ((b2r2_formats[i].types & flag) &&
		    b2r2_formats[i].fourcc == fourcc)
			return &b2r2_formats[i];
	}
	return NULL;
}

static const struct b2r2_fmt *default_fmt(bool is_output)
{
	return find_fmt(is_output ? V4L2_PIX_FMT_YUV420MB : V4L2_PIX_FMT_XRGB32,
			is_output);
}

static void b2r2_set_plugs(struct b2r2_dev *b2r2)
{
	static const u32 op[] = { PLUGS1_OP2, PLUGS2_OP2, PLUGS3_OP2, PLUGT_OP2 };
	static const u32 ch[] = { PLUGS1_CHZ, PLUGS2_CHZ, PLUGS3_CHZ, PLUGT_CHZ };
	static const u32 mg[] = { PLUGS1_MSZ, PLUGS2_MSZ, PLUGS3_MSZ, PLUGT_MSZ };
	static const u32 pg[] = { PLUGS1_PGZ, PLUGS2_PGZ, PLUGS3_PGZ, PLUGT_PGZ };
	unsigned int i;

	for (i = 0; i < 4; i++) {
		writel(B2R2_PLUG_OP_64, b2r2->base + op[i]);
		writel(B2R2_PLUG_CH_32, b2r2->base + ch[i]);
		writel(B2R2_PLUG_MG_32, b2r2->base + mg[i]);
		writel(B2R2_PLUG_PG_256, b2r2->base + pg[i]);
	}
}

static int b2r2_hw_reset(struct b2r2_dev *b2r2)
{
	int timeout = 1500;

	writel(readl(b2r2->base + BLT_CTL) | BLT_CTL_SOFT_RESET,
	       b2r2->base + BLT_CTL);
	writel(0, b2r2->base + BLT_CTL);

	while (timeout-- > 0 && !(readl(b2r2->base + BLT_STA1) & BLT_STA1_IDLE))
		cpu_relax();

	if (timeout <= 0) {
		dev_warn(b2r2->dev, "soft reset timed out (STA1=0x%08x)\n",
			 readl(b2r2->base + BLT_STA1));
		return -ETIMEDOUT;
	}

	writel(0, b2r2->base + BLT_ITM0);
	writel(0, b2r2->base + BLT_ITM1);
	writel(0, b2r2->base + BLT_ITM2);
	writel(0, b2r2->base + BLT_ITM3);
	writel(BLT_ITS_MASK, b2r2->base + BLT_ITS);
	return 0;
}

static void b2r2_finish_job(struct b2r2_dev *b2r2, enum vb2_buffer_state state)
{
	struct vb2_v4l2_buffer *src, *dst;
	struct b2r2_ctx *ctx;
	unsigned long flags;

	spin_lock_irqsave(&b2r2->irqlock, flags);
	ctx = b2r2->curr_ctx;
	b2r2->curr_ctx = NULL;
	spin_unlock_irqrestore(&b2r2->irqlock, flags);

	if (!ctx)
		return;

	src = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
	dst = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);

	if (src && dst) {
		dst->vb2_buf.timestamp = src->vb2_buf.timestamp;
		dst->flags = src->flags;
		dst->sequence = ctx->sequence++;
		v4l2_m2m_buf_done(src, state);
		v4l2_m2m_buf_done(dst, state);
	} else {
		if (src)
			v4l2_m2m_buf_done(src, VB2_BUF_STATE_ERROR);
		if (dst)
			v4l2_m2m_buf_done(dst, VB2_BUF_STATE_ERROR);
	}

	v4l2_m2m_job_finish(b2r2->m2m_dev, ctx->fh.m2m_ctx);
}

static irqreturn_t b2r2_irq_handler(int irq, void *dev_id)
{
	struct b2r2_dev *b2r2 = dev_id;
	u32 status;

	if (!READ_ONCE(b2r2->hw_ready))
		return IRQ_NONE;

	status = readl(b2r2->base + BLT_ITS);
	if (!(status & BLT_ITS_MASK))
		return IRQ_NONE;

	/* Ack and mask handled interrupt */
	writel(status, b2r2->base + BLT_ITS);
	writel(readl(b2r2->base + BLT_ITM0) & ~BLT_ITS_AQ1_LNA_REACHED,
	       b2r2->base + BLT_ITM0);

	if (status & BLT_ITS_AQ1_LNA_REACHED) {
		unsigned long flags;
		bool is_sync;

		cancel_delayed_work(&b2r2->timeout_work);
		spin_lock_irqsave(&b2r2->irqlock, flags);
		is_sync = b2r2->sync_active;
		if (is_sync) {
			b2r2->sync_active = false;
			b2r2->sync_err = 0;
		}
		spin_unlock_irqrestore(&b2r2->irqlock, flags);
		if (is_sync)
			complete(&b2r2->sync_done);
		else
			b2r2_finish_job(b2r2, VB2_BUF_STATE_DONE);
	}

	return IRQ_HANDLED;
}

static void b2r2_timeout_work(struct work_struct *work)
{
	struct b2r2_dev *b2r2 = container_of(to_delayed_work(work),
					     struct b2r2_dev, timeout_work);
	unsigned long flags;
	bool is_sync;

	spin_lock_irqsave(&b2r2->irqlock, flags);
	is_sync = b2r2->sync_active;
	if (!is_sync && !b2r2->curr_ctx) {
		spin_unlock_irqrestore(&b2r2->irqlock, flags);
		return;
	}
	if (is_sync) {
		b2r2->sync_active = false;
		b2r2->sync_err = -ETIMEDOUT;
	}
	spin_unlock_irqrestore(&b2r2->irqlock, flags);

	dev_err(b2r2->dev,
		"job timeout: STA1=0x%08x ITS=0x%08x AQ1_STA=0x%08x AQ1_IP=0x%08x AQ1_LNA=0x%08x\n",
		readl(b2r2->base + BLT_STA1),
		readl(b2r2->base + BLT_ITS),
		readl(b2r2->base + BLT_AQ1_STA),
		readl(b2r2->base + BLT_AQ1_IP),
		readl(b2r2->base + BLT_AQ1_LNA));
	b2r2_hw_reset(b2r2);
	if (is_sync)
		complete(&b2r2->sync_done);
	else
		b2r2_finish_job(b2r2, VB2_BUF_STATE_ERROR);
}

static const u32 *select_ivmx(const struct b2r2_fmt *src,
			      const struct b2r2_fmt *dst)
{
	if (src->is_yuv && !dst->is_yuv) {
		if (src->is_vuy)
			return dst->is_bgr ? vmx_yvu_to_bgr_601 :
					     vmx_yvu_to_rgb_601;
		return dst->is_bgr ? vmx_yuv_to_bgr_601 : vmx_yuv_to_rgb_601;
	}
	if (!src->is_yuv && dst->is_yuv)
		return src->is_bgr ? vmx_bgr_to_yuv_601 : vmx_rgb_to_yuv_601;
	if (!src->is_yuv && !dst->is_yuv && src->is_bgr != dst->is_bgr)
		return vmx_rgb_to_bgr;
	return NULL;
}

static int b2r2_build_nodes_ext(struct b2r2_dev *b2r2,
				const struct b2r2_q_data *sq,
				const struct b2r2_q_data *dq,
				u32 crop_w, u32 crop_h,
				dma_addr_t src_dma, dma_addr_t dst_dma)
{
	const struct b2r2_fmt *sf = sq->fmt;
	const struct b2r2_fmt *df = dq->fmt;
	const u32 *vmx = select_ivmx(sf, df);
	u32 src_w = crop_w, src_h = crop_h;
	u32 dst_w = dq->width, dst_h = dq->height;
	u32 h_scf = (src_w << 10) / dst_w;
	u32 v_scf = (src_h << 10) / dst_h;
	bool need_rescale = sf->is_420_sp || src_w != dst_w || src_h != dst_h;
	u32 strip_w = need_rescale ?
		min_t(u32, B2R2_STRIP_WIDTH,
		      max_t(u32, 16, (B2R2_STRIP_WIDTH * dst_w) / src_w)) :
		dst_w;
	u32 num_nodes = DIV_ROUND_UP(dst_w, strip_w);
	u32 src_pitch = sq->bytesperline;
	u32 dst_pitch = dq->bytesperline;
	dma_addr_t chroma_dma = src_dma + src_pitch * sq->height;
	u32 i;

	/* Also enable S1/S2/S3/T byte count / clean ACK */
	if (num_nodes == 0 || num_nodes > B2R2_MAX_NODES)
		return -EINVAL;

	for (i = 0; i < num_nodes; i++) {
		struct b2r2_hw_node *n = &b2r2->nodes[i];
		u32 dx = i * strip_w;
		u32 dw = min_t(u32, strip_w, dst_w - dx);
		u32 sx = (dx * h_scf) >> 10;
		u32 sw = min_t(u32, DIV_ROUND_UP(dw * h_scf, 1024), src_w - sx);
		u32 fctl = 0;
		bool last = (i == num_nodes - 1);

		memset(n, 0, sizeof(*n));
		n->nip = last ? 0 : (u32)(b2r2->nodes_dma + (i + 1) * sizeof(*n));
		n->ack = B2R2_ACK_BYPASS_S2_S3;

		/* Target */
		n->tba = (u32)dst_dma;
		n->tty = dst_pitch | df->native | B2R2_TY_ALPHA_RANGE_255 |
			 B2R2_TY_HSO_L2R | B2R2_TY_VSO_T2B |
			 (df->big_endian ? B2R2_TY_BIG_ENDIAN : 0);
		n->txy = dx;
		n->tsz = dw | (dst_h << 16);

		if (sf->is_420_sp) {
			/* Source 2: interleaved UV chroma, Source 3: Y luma */
			n->cic = B2R2_CIC_SOURCE_2 | B2R2_CIC_SOURCE_3 |
				 B2R2_CIC_FILTER_CONTROL |
				 B2R2_CIC_RESIZE_CHROMA |
				 B2R2_CIC_RESIZE_LUMA;
			n->ins = B2R2_INS_S2_FETCH | B2R2_INS_S3_FETCH |
				 B2R2_INS_RESCALE2D_EN;

			n->s2ba = (u32)chroma_dma;
			n->s2ty = src_pitch | sf->native |
				  B2R2_TY_HSO_L2R | B2R2_TY_VSO_T2B;
			n->s2xy = sx >> 1;
			n->s2sz = ((sw + 1) >> 1) | (((src_h + 1) >> 1) << 16);

			n->s3ba = (u32)src_dma;
			n->s3ty = src_pitch | sf->native |
				  B2R2_TY_HSO_L2R | B2R2_TY_VSO_T2B;
			n->s3xy = sx;
			n->s3sz = sw | (src_h << 16);

			/* Chroma resizer (always half-res in 4:2:0) */
			fctl |= B2R2_FCTL_HF2D_RSZ | B2R2_FCTL_VF2D_RSZ |
				B2R2_FCTL_HF2D_FLT | B2R2_FCTL_VF2D_FLT;
			n->rsf = (h_scf >> 1) | ((v_scf >> 1) << 16);
			n->rzi = B2R2_RZI_HNB_REPEAT_3 | B2R2_RZI_VNB_REPEAT_2;
			n->hfp = (u32)((h_scf >> 1) > 1024 ?
				       b2r2->h_down_coeffs_dma :
				       b2r2->h_coeffs_dma);
			n->vfp = (u32)((v_scf >> 1) > 1024 ?
				       b2r2->v_down_coeffs_dma :
				       b2r2->v_coeffs_dma);

			/* Luma resizer */
			fctl |= B2R2_FCTL_LUMA_HF2D_RSZ |
				B2R2_FCTL_LUMA_VF2D_RSZ;
			if (src_w != dst_w) {
				fctl |= B2R2_FCTL_LUMA_HF2D_FLT;
				n->y_hfp = (u32)(h_scf > 1024 ?
						 b2r2->h_down_coeffs_dma :
						 b2r2->h_coeffs_dma);
			}
			if (src_h != dst_h) {
				fctl |= B2R2_FCTL_LUMA_VF2D_FLT;
				n->y_vfp = (u32)(v_scf > 1024 ?
						 b2r2->v_down_coeffs_dma :
						 b2r2->v_coeffs_dma);
			}
			n->y_rsf = h_scf | (v_scf << 16);
			n->y_rzi = B2R2_RZI_HNB_REPEAT_3 | B2R2_RZI_VNB_REPEAT_2;
			n->fctl = fctl;
		} else if (!need_rescale && !vmx && sf->fourcc == df->fourcc) {
			/* Fast direct copy on S1 */
			n->cic = B2R2_CIC_SOURCE_1;
			n->ins = B2R2_INS_S1_DIRECT_COPY;
			n->ack = 0;
			n->s1ba = (u32)src_dma;
			n->s1ty = src_pitch | sf->native |
				  B2R2_TY_ALPHA_RANGE_255 |
				  B2R2_TY_HSO_L2R | B2R2_TY_VSO_T2B |
				  (sf->big_endian ? B2R2_TY_BIG_ENDIAN : 0);
			n->s1xy = sx;
			n->s1sz = sw | (src_h << 16);
		} else {
			/* Single-buffer source on S2 */
			n->cic = B2R2_CIC_SOURCE_2;
			n->ins = B2R2_INS_S2_FETCH;
			n->s2ba = (u32)src_dma;
			n->s2ty = src_pitch | sf->native |
				  B2R2_TY_ALPHA_RANGE_255 |
				  B2R2_TY_HSO_L2R | B2R2_TY_VSO_T2B |
				  (sf->big_endian ? B2R2_TY_BIG_ENDIAN : 0);
			n->s2xy = sx;
			n->s2sz = sw | (src_h << 16);

			if (need_rescale) {
				n->cic |= B2R2_CIC_FILTER_CONTROL |
					  B2R2_CIC_RESIZE_CHROMA;
				n->ins |= B2R2_INS_RESCALE2D_EN;
				fctl = B2R2_FCTL_HF2D_RSZ | B2R2_FCTL_VF2D_RSZ |
				       B2R2_FCTL_HF2D_FLT | B2R2_FCTL_VF2D_FLT;
				n->fctl = fctl;
				n->rsf = h_scf | (v_scf << 16);
				n->rzi = B2R2_RZI_HNB_REPEAT_3 |
					 B2R2_RZI_VNB_REPEAT_2;
				n->hfp = (u32)(h_scf > 1024 ?
					       b2r2->h_down_coeffs_dma :
					       b2r2->h_coeffs_dma);
				n->vfp = (u32)(v_scf > 1024 ?
					       b2r2->v_down_coeffs_dma :
					       b2r2->v_coeffs_dma);
			}
		}

		if (vmx) {
			n->cic |= B2R2_CIC_IVMX;
			n->ins |= B2R2_INS_IVMX_EN;
			n->ivmx[0] = vmx[0];
			n->ivmx[1] = vmx[1];
			n->ivmx[2] = vmx[2];
			n->ivmx[3] = vmx[3];
		}

		/*
		 * Pack enabled groups sequentially at node+0x20 to match
		 * the DB8500 B2R2 hardware DMA node loader.
		 */
		{
			u32 *p = (u32 *)n + 8; /* start after GROUP0+GROUP1 */
			u32 s1[4] = { n->s1ba, n->s1ty, n->s1xy, n->s1sz };
			u32 s2[4] = { n->s2ba, n->s2ty, n->s2xy, n->s2sz };
			u32 s3[4] = { n->s3ba, n->s3ty, n->s3xy, n->s3sz };
			u32 fc[2] = { n->fctl, n->pmk };
			u32 rc[4] = { n->rsf, n->rzi, n->hfp, n->vfp };
			u32 rl[4] = { n->y_rsf, n->y_rzi, n->y_hfp, n->y_vfp };
			u32 mx[4] = { n->ivmx[0], n->ivmx[1],
				      n->ivmx[2], n->ivmx[3] };
			u32 cic = n->cic;

			if (cic & B2R2_CIC_SOURCE_1) {
				memcpy(p, s1, sizeof(s1));
				p += 4;
			}
			if (cic & B2R2_CIC_SOURCE_2) {
				memcpy(p, s2, sizeof(s2));
				p += 4;
			}
			if (cic & B2R2_CIC_SOURCE_3) {
				memcpy(p, s3, sizeof(s3));
				p += 4;
			}
			if (cic & B2R2_CIC_FILTER_CONTROL) {
				memcpy(p, fc, sizeof(fc));
				p += 2;
			}
			if (cic & B2R2_CIC_RESIZE_CHROMA) {
				memcpy(p, rc, sizeof(rc));
				p += 4;
			}
			if (cic & B2R2_CIC_RESIZE_LUMA) {
				memcpy(p, rl, sizeof(rl));
				p += 4;
			}
			if (cic & B2R2_CIC_IVMX) {
				memcpy(p, mx, sizeof(mx));
				p += 4;
			}
		}
	}

	return num_nodes;
}

static int b2r2_build_nodes(struct b2r2_dev *b2r2, struct b2r2_ctx *ctx,
			    dma_addr_t src_dma, dma_addr_t dst_dma)
{
	return b2r2_build_nodes_ext(b2r2, &ctx->q_data[0], &ctx->q_data[1],
				    ctx->q_data[0].width, ctx->q_data[0].height,
				    src_dma, dst_dma);
}

static void b2r2_kick_aq1(struct b2r2_dev *b2r2, int num_nodes)
{
	dma_addr_t last_dma = b2r2->nodes_dma +
			      (num_nodes - 1) * sizeof(struct b2r2_hw_node);

	b2r2_set_plugs(b2r2);
	writel(BLT_ITS_AQ1_LNA_REACHED, b2r2->base + BLT_ITS);
	writel(readl(b2r2->base + BLT_ITM0) | BLT_ITS_AQ1_LNA_REACHED,
	       b2r2->base + BLT_ITM0);
	writel(BLT_AQ_EN | BLT_AQ_PRIOR_3, b2r2->base + BLT_AQ1_CTL);
	writel((u32)b2r2->nodes_dma, b2r2->base + BLT_AQ1_IP);
	wmb();
	writel((u32)last_dma, b2r2->base + BLT_AQ1_LNA);
}

bool u8500_b2r2_available(void)
{
	bool avail;

	mutex_lock(&g_b2r2_lock);
	avail = (g_b2r2 != NULL);
	mutex_unlock(&g_b2r2_lock);
	return avail;
}
EXPORT_SYMBOL_GPL(u8500_b2r2_available);

int u8500_b2r2_convert_st12(dma_addr_t src_dma, u32 src_w, u32 src_h,
			    u32 crop_w, u32 crop_h,
			    dma_addr_t dst_dma, u32 dst_w, u32 dst_h,
			    u32 dst_fourcc)
{
	struct b2r2_dev *b2r2;
	struct b2r2_q_data sq, dq;
	const struct b2r2_fmt *sf, *df;
	unsigned long flags;
	int num_nodes, ret, wait;

	sf = find_fmt(V4L2_PIX_FMT_YUV420MB, true);
	df = find_fmt(dst_fourcc, false);
	if (!sf || !df)
		return -EINVAL;
	if (!crop_w || !crop_h || crop_w > src_w || crop_h > src_h ||
	    !dst_w || !dst_h)
		return -EINVAL;

	mutex_lock(&g_b2r2_lock);
	b2r2 = g_b2r2;
	if (!b2r2) {
		mutex_unlock(&g_b2r2_lock);
		return -ENODEV;
	}

	mutex_lock(&b2r2->dev_mutex);
	mutex_unlock(&g_b2r2_lock);

	/* Wait briefly if an M2M userspace blit is currently in flight */
	for (wait = 0; wait < 200; wait++) {
		spin_lock_irqsave(&b2r2->irqlock, flags);
		if (!b2r2->curr_ctx && !b2r2->sync_active) {
			spin_unlock_irqrestore(&b2r2->irqlock, flags);
			break;
		}
		spin_unlock_irqrestore(&b2r2->irqlock, flags);
		usleep_range(500, 1000);
	}
	if (wait == 200) {
		mutex_unlock(&b2r2->dev_mutex);
		return -EBUSY;
	}

	ret = pm_runtime_resume_and_get(b2r2->dev);
	if (ret < 0) {
		mutex_unlock(&b2r2->dev_mutex);
		return ret;
	}

	sq.fmt = sf;
	sq.width = src_w;
	sq.height = src_h;
	sq.bytesperline = src_w;
	sq.sizeimage = (src_w * src_h * sf->bpp) / 8;

	dq.fmt = df;
	dq.width = dst_w;
	dq.height = dst_h;
	dq.bytesperline = (dst_w * df->pitch_bpp) / 8;
	dq.sizeimage = (dst_w * dst_h * df->bpp) / 8;

	num_nodes = b2r2_build_nodes_ext(b2r2, &sq, &dq, crop_w, crop_h,
					 src_dma, dst_dma);
	if (num_nodes < 0) {
		ret = num_nodes;
		goto out_pm;
	}

	reinit_completion(&b2r2->sync_done);
	schedule_delayed_work(&b2r2->timeout_work,
			      msecs_to_jiffies(B2R2_JOB_TIMEOUT_MS));
	spin_lock_irqsave(&b2r2->irqlock, flags);
	b2r2->sync_active = true;
	b2r2->sync_err = 0;
	b2r2_kick_aq1(b2r2, num_nodes);
	spin_unlock_irqrestore(&b2r2->irqlock, flags);

	if (!wait_for_completion_timeout(&b2r2->sync_done,
					 msecs_to_jiffies(B2R2_JOB_TIMEOUT_MS + 100))) {
		cancel_delayed_work_sync(&b2r2->timeout_work);
		spin_lock_irqsave(&b2r2->irqlock, flags);
		b2r2->sync_active = false;
		spin_unlock_irqrestore(&b2r2->irqlock, flags);
		b2r2_hw_reset(b2r2);
		ret = -ETIMEDOUT;
	} else {
		cancel_delayed_work_sync(&b2r2->timeout_work);
		ret = b2r2->sync_err;
	}

out_pm:
	pm_runtime_mark_last_busy(b2r2->dev);
	pm_runtime_put_autosuspend(b2r2->dev);
	mutex_unlock(&b2r2->dev_mutex);
	return ret;
}
EXPORT_SYMBOL_GPL(u8500_b2r2_convert_st12);

static void b2r2_device_run(void *priv)
{
	struct b2r2_ctx *ctx = priv;
	struct b2r2_dev *b2r2 = ctx->b2r2;
	struct vb2_v4l2_buffer *src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	struct vb2_v4l2_buffer *dst = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	dma_addr_t src_dma = vb2_dma_contig_plane_dma_addr(&src->vb2_buf, 0);
	dma_addr_t dst_dma = vb2_dma_contig_plane_dma_addr(&dst->vb2_buf, 0);
	unsigned long flags;
	int num_nodes;

	num_nodes = b2r2_build_nodes(b2r2, ctx, src_dma, dst_dma);
	if (num_nodes < 0) {
		b2r2->curr_ctx = ctx;
		b2r2_finish_job(b2r2, VB2_BUF_STATE_ERROR);
		return;
	}

	schedule_delayed_work(&b2r2->timeout_work,
			      msecs_to_jiffies(B2R2_JOB_TIMEOUT_MS));
	spin_lock_irqsave(&b2r2->irqlock, flags);
	b2r2->curr_ctx = ctx;
	b2r2_kick_aq1(b2r2, num_nodes);
	spin_unlock_irqrestore(&b2r2->irqlock, flags);
}

static const struct v4l2_m2m_ops b2r2_m2m_ops = {
	.device_run = b2r2_device_run,
};

/* --- V4L2 ioctls --- */

static int b2r2_querycap(struct file *file, void *priv,
			 struct v4l2_capability *cap)
{
	strscpy(cap->driver, B2R2_NAME, sizeof(cap->driver));
	strscpy(cap->card, "DB8500 B2R2 2D blitter", sizeof(cap->card));
	strscpy(cap->bus_info, "platform:" B2R2_NAME, sizeof(cap->bus_info));
	return 0;
}

static int b2r2_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	bool is_out = V4L2_TYPE_IS_OUTPUT(f->type);
	u32 flag = is_out ? B2R2_FMT_OUTPUT : B2R2_FMT_CAPTURE;
	unsigned int i, idx = 0;

	for (i = 0; i < ARRAY_SIZE(b2r2_formats); i++) {
		if (!(b2r2_formats[i].types & flag))
			continue;
		if (idx == f->index) {
			f->pixelformat = b2r2_formats[i].fourcc;
			return 0;
		}
		idx++;
	}
	return -EINVAL;
}

static void b2r2_calc_pix(struct v4l2_pix_format *pix,
			  const struct b2r2_fmt *fmt,
			  const struct b2r2_ctx *ctx, bool is_out)
{
	pix->width = clamp_t(u32, ALIGN(pix->width, 16),
			     B2R2_MIN_WIDTH, B2R2_MAX_WIDTH);
	pix->height = clamp_t(u32, ALIGN(pix->height, 2),
			      B2R2_MIN_HEIGHT, B2R2_MAX_HEIGHT);
	pix->pixelformat = fmt->fourcc;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = (pix->width * fmt->pitch_bpp) / 8;
	pix->sizeimage = (pix->width * pix->height * fmt->bpp) / 8;
	if (is_out) {
		if (pix->colorspace == V4L2_COLORSPACE_DEFAULT ||
		    pix->colorspace > V4L2_COLORSPACE_DCI_P3)
			pix->colorspace = fmt->is_yuv ?
					  V4L2_COLORSPACE_SMPTE170M :
					  V4L2_COLORSPACE_SRGB;
	} else if (ctx) {
		pix->colorspace = ctx->colorspace;
		pix->xfer_func = ctx->xfer_func;
		pix->ycbcr_enc = ctx->ycbcr_enc;
		pix->quantization = ctx->quantization;
	} else {
		pix->colorspace = fmt->is_yuv ? V4L2_COLORSPACE_SMPTE170M :
						V4L2_COLORSPACE_SRGB;
	}
}

static int b2r2_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct b2r2_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	struct b2r2_q_data *q = get_q_data(ctx, f->type);
	struct v4l2_pix_format *pix = &f->fmt.pix;

	pix->width = q->width;
	pix->height = q->height;
	pix->pixelformat = q->fmt->fourcc;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = q->bytesperline;
	pix->sizeimage = q->sizeimage;
	pix->colorspace = ctx->colorspace;
	pix->xfer_func = ctx->xfer_func;
	pix->ycbcr_enc = ctx->ycbcr_enc;
	pix->quantization = ctx->quantization;
	return 0;
}

static int b2r2_try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct b2r2_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	bool is_out = V4L2_TYPE_IS_OUTPUT(f->type);
	const struct b2r2_fmt *fmt = find_fmt(f->fmt.pix.pixelformat, is_out);

	if (!fmt)
		fmt = default_fmt(is_out);
	b2r2_calc_pix(&f->fmt.pix, fmt, ctx, is_out);
	return 0;
}

static int b2r2_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct b2r2_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	struct vb2_queue *vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);
	bool is_out = V4L2_TYPE_IS_OUTPUT(f->type);
	const struct b2r2_fmt *fmt;
	struct b2r2_q_data *q;

	if (vb2_is_busy(vq))
		return -EBUSY;

	fmt = find_fmt(f->fmt.pix.pixelformat, is_out);
	if (!fmt)
		fmt = default_fmt(is_out);
	b2r2_calc_pix(&f->fmt.pix, fmt, ctx, is_out);

	q = get_q_data(ctx, f->type);
	q->width = f->fmt.pix.width;
	q->height = f->fmt.pix.height;
	q->bytesperline = f->fmt.pix.bytesperline;
	q->sizeimage = f->fmt.pix.sizeimage;
	q->fmt = fmt;
	if (is_out) {
		ctx->colorspace = f->fmt.pix.colorspace;
		ctx->xfer_func = f->fmt.pix.xfer_func;
		ctx->ycbcr_enc = f->fmt.pix.ycbcr_enc;
		ctx->quantization = f->fmt.pix.quantization;
	}
	return 0;
}

static long b2r2_default_ioctl(struct file *file, void *fh, bool valid_prio,
			       unsigned int cmd, void *arg)
{
	struct b2r2_ctx *ctx = fh_to_ctx(file_to_v4l2_fh(file));
	struct b2r2_buf_phys *bp = arg;
	struct vb2_queue *vq;
	struct vb2_buffer *vb;

	if (cmd != VIDIOC_B2R2_GET_OUT_PHYS)
		return -ENOTTY;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, V4L2_BUF_TYPE_VIDEO_OUTPUT);
	if (!vq || bp->index >= vb2_get_num_buffers(vq))
		return -EINVAL;
	vb = vb2_get_buffer(vq, bp->index);
	if (!vb)
		return -EINVAL;
	bp->phys_addr = (u32)vb2_dma_contig_plane_dma_addr(vb, 0);
	return 0;
}

static const struct v4l2_ioctl_ops b2r2_ioctl_ops = {
	.vidioc_querycap		= b2r2_querycap,
	.vidioc_enum_fmt_vid_cap	= b2r2_enum_fmt,
	.vidioc_g_fmt_vid_cap		= b2r2_g_fmt,
	.vidioc_try_fmt_vid_cap		= b2r2_try_fmt,
	.vidioc_s_fmt_vid_cap		= b2r2_s_fmt,
	.vidioc_enum_fmt_vid_out	= b2r2_enum_fmt,
	.vidioc_g_fmt_vid_out		= b2r2_g_fmt,
	.vidioc_try_fmt_vid_out		= b2r2_try_fmt,
	.vidioc_s_fmt_vid_out		= b2r2_s_fmt,

	.vidioc_reqbufs			= v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf		= v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf			= v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf			= v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf		= v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs		= v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf			= v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon		= v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff		= v4l2_m2m_ioctl_streamoff,
	.vidioc_default			= b2r2_default_ioctl,
};

/* --- vb2 --- */

static int b2r2_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
			    unsigned int *nplanes, unsigned int sizes[],
			    struct device *alloc_devs[])
{
	struct b2r2_ctx *ctx = vb2_get_drv_priv(vq);
	struct b2r2_q_data *q = get_q_data(ctx, vq->type);

	if (*nplanes)
		return sizes[0] < q->sizeimage ? -EINVAL : 0;
	*nplanes = 1;
	sizes[0] = q->sizeimage;
	return 0;
}

static int b2r2_buf_prepare(struct vb2_buffer *vb)
{
	struct b2r2_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct b2r2_q_data *q = get_q_data(ctx, vb->vb2_queue->type);

	if (vb2_plane_size(vb, 0) < q->sizeimage)
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, q->sizeimage);
	return 0;
}

static void b2r2_buf_queue(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct b2r2_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, vbuf);
}

static void b2r2_stop_streaming(struct vb2_queue *vq)
{
	struct b2r2_ctx *ctx = vb2_get_drv_priv(vq);
	struct vb2_v4l2_buffer *vbuf;

	for (;;) {
		if (V4L2_TYPE_IS_OUTPUT(vq->type))
			vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
		else
			vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
		if (!vbuf)
			break;
		v4l2_m2m_buf_done(vbuf, VB2_BUF_STATE_ERROR);
	}
}

static const struct vb2_ops b2r2_vb2_ops = {
	.queue_setup	= b2r2_queue_setup,
	.buf_prepare	= b2r2_buf_prepare,
	.buf_queue	= b2r2_buf_queue,
	.stop_streaming	= b2r2_stop_streaming,
};

static int b2r2_queue_init(void *priv, struct vb2_queue *src_vq,
			   struct vb2_queue *dst_vq)
{
	struct b2r2_ctx *ctx = priv;
	struct b2r2_dev *b2r2 = ctx->b2r2;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->drv_priv = ctx;
	src_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src_vq->ops = &b2r2_vb2_ops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &b2r2->dev_mutex;
	src_vq->dev = b2r2->dev;
	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dst_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	dst_vq->drv_priv = ctx;
	dst_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	dst_vq->ops = &b2r2_vb2_ops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &b2r2->dev_mutex;
	dst_vq->dev = b2r2->dev;
	return vb2_queue_init(dst_vq);
}

/* --- file ops --- */

static int b2r2_power_on(struct b2r2_dev *b2r2)
{
	int ret;

	if (b2r2->hw_ready)
		return 0;

	if (b2r2->vsupply) {
		ret = regulator_enable(b2r2->vsupply);
		if (ret) {
			dev_err(b2r2->dev, "regulator_enable failed: %d\n", ret);
			return ret;
		}
	}

	ret = clk_prepare_enable(b2r2->clk);
	if (ret) {
		dev_err(b2r2->dev, "clk_prepare_enable failed: %d\n", ret);
		if (b2r2->vsupply)
			regulator_disable(b2r2->vsupply);
		return ret;
	}

	ret = b2r2_hw_reset(b2r2);
	if (ret) {
		clk_disable_unprepare(b2r2->clk);
		if (b2r2->vsupply)
			regulator_disable(b2r2->vsupply);
		return ret;
	}

	b2r2->hw_ready = true;
	return 0;
}

static void b2r2_power_off(struct b2r2_dev *b2r2)
{
	if (!b2r2->hw_ready)
		return;
	writel(0, b2r2->base + BLT_ITM0);
	clk_disable_unprepare(b2r2->clk);
	if (b2r2->vsupply)
		regulator_disable(b2r2->vsupply);
	b2r2->hw_ready = false;
}

static int b2r2_open(struct file *file)
{
	struct b2r2_dev *b2r2 = video_drvdata(file);
	struct b2r2_ctx *ctx;
	struct v4l2_pix_format pix;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->b2r2 = b2r2;
	v4l2_fh_init(&ctx->fh, video_devdata(file));
	file->private_data = &ctx->fh;

	ctx->colorspace = V4L2_COLORSPACE_SMPTE170M;
	ctx->xfer_func = V4L2_XFER_FUNC_DEFAULT;
	ctx->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	ctx->quantization = V4L2_QUANTIZATION_DEFAULT;

	memset(&pix, 0, sizeof(pix));
	ctx->q_data[0].fmt = default_fmt(true);
	pix.width = 128;
	pix.height = 128;
	b2r2_calc_pix(&pix, ctx->q_data[0].fmt, ctx, true);
	ctx->colorspace = pix.colorspace;
	ctx->q_data[0].width = pix.width;
	ctx->q_data[0].height = pix.height;
	ctx->q_data[0].bytesperline = pix.bytesperline;
	ctx->q_data[0].sizeimage = pix.sizeimage;

	ctx->q_data[1].fmt = default_fmt(false);
	pix.width = 128;
	pix.height = 128;
	b2r2_calc_pix(&pix, ctx->q_data[1].fmt, ctx, false);
	ctx->q_data[1].width = pix.width;
	ctx->q_data[1].height = pix.height;
	ctx->q_data[1].bytesperline = pix.bytesperline;
	ctx->q_data[1].sizeimage = pix.sizeimage;

	if (mutex_lock_interruptible(&b2r2->dev_mutex)) {
		kfree(ctx);
		return -ERESTARTSYS;
	}

	ret = pm_runtime_resume_and_get(b2r2->dev);
	if (ret < 0) {
		mutex_unlock(&b2r2->dev_mutex);
		kfree(ctx);
		return ret;
	}
	b2r2->open_count++;

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(b2r2->m2m_dev, ctx, b2r2_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		b2r2->open_count--;
		pm_runtime_put_sync(b2r2->dev);
		mutex_unlock(&b2r2->dev_mutex);
		kfree(ctx);
		return ret;
	}

	v4l2_fh_add(&ctx->fh, file);
	mutex_unlock(&b2r2->dev_mutex);
	return 0;
}

static int b2r2_release(struct file *file)
{
	struct b2r2_dev *b2r2 = video_drvdata(file);
	struct b2r2_ctx *ctx = fh_to_ctx(file->private_data);

	mutex_lock(&b2r2->dev_mutex);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	v4l2_fh_del(&ctx->fh, file);
	v4l2_fh_exit(&ctx->fh);
	b2r2->open_count--;
	pm_runtime_put_sync(b2r2->dev);
	mutex_unlock(&b2r2->dev_mutex);
	kfree(ctx);
	return 0;
}

static const struct v4l2_file_operations b2r2_fops = {
	.owner		= THIS_MODULE,
	.open		= b2r2_open,
	.release	= b2r2_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

/* --- platform driver --- */

static int b2r2_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct b2r2_dev *b2r2;
	int ret;

	b2r2 = devm_kzalloc(dev, sizeof(*b2r2), GFP_KERNEL);
	if (!b2r2)
		return -ENOMEM;

	b2r2->dev = dev;
	mutex_init(&b2r2->dev_mutex);
	spin_lock_init(&b2r2->irqlock);
	init_completion(&b2r2->sync_done);
	INIT_DELAYED_WORK(&b2r2->timeout_work, b2r2_timeout_work);

	b2r2->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(b2r2->base))
		return PTR_ERR(b2r2->base);

	b2r2->irq = platform_get_irq(pdev, 0);
	if (b2r2->irq < 0)
		return b2r2->irq;

	b2r2->vsupply = devm_regulator_get_optional(dev, "vsupply");
	if (IS_ERR(b2r2->vsupply)) {
		if (PTR_ERR(b2r2->vsupply) == -ENODEV)
			b2r2->vsupply = NULL;
		else
			return PTR_ERR(b2r2->vsupply);
	}

	b2r2->clk = devm_clk_get(dev, "b2r2clk");
	if (IS_ERR(b2r2->clk))
		return dev_err_probe(dev, PTR_ERR(b2r2->clk),
				     "failed to get b2r2clk\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	b2r2->nodes = dmam_alloc_coherent(dev,
					  B2R2_MAX_NODES * sizeof(*b2r2->nodes),
					  &b2r2->nodes_dma, GFP_KERNEL);
	if (!b2r2->nodes)
		return -ENOMEM;

	b2r2->h_coeffs = dmam_alloc_coherent(dev, sizeof(bilinear_h_coeffs),
					     &b2r2->h_coeffs_dma, GFP_KERNEL);
	b2r2->v_coeffs = dmam_alloc_coherent(dev, sizeof(bilinear_v_coeffs),
					     &b2r2->v_coeffs_dma, GFP_KERNEL);
	b2r2->h_down_coeffs = dmam_alloc_coherent(dev,
						  sizeof(downscale_h_coeffs),
						  &b2r2->h_down_coeffs_dma,
						  GFP_KERNEL);
	b2r2->v_down_coeffs = dmam_alloc_coherent(dev,
						  sizeof(downscale_v_coeffs),
						  &b2r2->v_down_coeffs_dma,
						  GFP_KERNEL);
	if (!b2r2->h_coeffs || !b2r2->v_coeffs ||
	    !b2r2->h_down_coeffs || !b2r2->v_down_coeffs)
		return -ENOMEM;
	memcpy(b2r2->h_coeffs, bilinear_h_coeffs, sizeof(bilinear_h_coeffs));
	memcpy(b2r2->v_coeffs, bilinear_v_coeffs, sizeof(bilinear_v_coeffs));
	memcpy(b2r2->h_down_coeffs, downscale_h_coeffs,
	       sizeof(downscale_h_coeffs));
	memcpy(b2r2->v_down_coeffs, downscale_v_coeffs,
	       sizeof(downscale_v_coeffs));

	ret = devm_request_irq(dev, b2r2->irq, b2r2_irq_handler,
			       IRQF_SHARED, B2R2_NAME, b2r2);
	if (ret)
		return ret;

	ret = v4l2_device_register(dev, &b2r2->v4l2_dev);
	if (ret)
		return ret;

	b2r2->m2m_dev = v4l2_m2m_init(&b2r2_m2m_ops);
	if (IS_ERR(b2r2->m2m_dev)) {
		ret = PTR_ERR(b2r2->m2m_dev);
		goto err_v4l2;
	}

	b2r2->vdev.fops = &b2r2_fops;
	b2r2->vdev.ioctl_ops = &b2r2_ioctl_ops;
	b2r2->vdev.lock = &b2r2->dev_mutex;
	b2r2->vdev.release = video_device_release_empty;
	b2r2->vdev.v4l2_dev = &b2r2->v4l2_dev;
	b2r2->vdev.vfl_dir = VFL_DIR_M2M;
	b2r2->vdev.device_caps = V4L2_CAP_VIDEO_M2M | V4L2_CAP_STREAMING;
	strscpy(b2r2->vdev.name, B2R2_NAME, sizeof(b2r2->vdev.name));
	video_set_drvdata(&b2r2->vdev, b2r2);

	ret = video_register_device(&b2r2->vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_m2m;

	platform_set_drvdata(pdev, b2r2);
	pm_runtime_set_autosuspend_delay(dev, 200);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	mutex_lock(&g_b2r2_lock);
	g_b2r2 = b2r2;
	mutex_unlock(&g_b2r2_lock);
	dev_info(dev, "DB8500 B2R2 V4L2 M2M registered as /dev/video%d (IRQ %d, runtime PM)\n",
		 b2r2->vdev.num, b2r2->irq);
	return 0;

err_m2m:
	v4l2_m2m_release(b2r2->m2m_dev);
err_v4l2:
	v4l2_device_unregister(&b2r2->v4l2_dev);
	return ret;
}

static void b2r2_remove(struct platform_device *pdev)
{
	struct b2r2_dev *b2r2 = platform_get_drvdata(pdev);

	mutex_lock(&g_b2r2_lock);
	if (g_b2r2 == b2r2)
		g_b2r2 = NULL;
	mutex_unlock(&g_b2r2_lock);

	cancel_delayed_work_sync(&b2r2->timeout_work);
	video_unregister_device(&b2r2->vdev);
	v4l2_m2m_release(b2r2->m2m_dev);
	v4l2_device_unregister(&b2r2->v4l2_dev);
	pm_runtime_disable(&pdev->dev);
	if (!pm_runtime_status_suspended(&pdev->dev))
		b2r2_power_off(b2r2);
}

static int b2r2_runtime_suspend(struct device *dev)
{
	struct b2r2_dev *b2r2 = dev_get_drvdata(dev);

	b2r2_power_off(b2r2);
	return 0;
}

static int b2r2_runtime_resume(struct device *dev)
{
	struct b2r2_dev *b2r2 = dev_get_drvdata(dev);

	return b2r2_power_on(b2r2);
}

static const struct dev_pm_ops b2r2_pm_ops = {
	RUNTIME_PM_OPS(b2r2_runtime_suspend, b2r2_runtime_resume, NULL)
};

static const struct of_device_id b2r2_of_match[] = {
	{ .compatible = "stericsson,db8500-b2r2" },
	{ }
};
MODULE_DEVICE_TABLE(of, b2r2_of_match);

static struct platform_driver b2r2_driver = {
	.probe	= b2r2_probe,
	.remove	= b2r2_remove,
	.driver	= {
		.name		= B2R2_NAME,
		.of_match_table	= b2r2_of_match,
		.pm		= pm_ptr(&b2r2_pm_ops),
	},
};
module_platform_driver(b2r2_driver);

MODULE_DESCRIPTION("ST-Ericsson DB8500 B2R2 V4L2 M2M driver");
MODULE_LICENSE("GPL");
