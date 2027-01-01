/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * MediaTek MT8163 video decoder (VDEC), V4L2 stateless driver (H.264 + HEVC).
 */

#ifndef _MT8163_VDEC_H
#define _MT8163_VDEC_H

#include <linux/clk.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-v4l2.h>

#define MVDEC_NAME		"mt8163-vdec"

/* Physical layout of the MT8163 VDEC register window (0x16000000..0x1602ffff). */
#define MVDEC_WIN_BASE		0x16000000
#define MVDEC_WIN_SIZE		0x30000
#define MVDEC_LARB1_BASE	0x16010000
#define MVDEC_LARB_MMU_EN_8173	0xf00
#define MVDEC_LARB_MMU_EN_8167	0xfc0

/* Offsets of the register blocks inside the window (verified vs libvcodecdrv.so). */
#define MVDEC_GCON		0x00000
#define MVDEC_MISC		0x20000
#define MVDEC_VLD		0x21000
#define MVDEC_VLD_TOP		0x21800
#define MVDEC_MC		0x22000
#define MVDEC_AVC_VLD		0x23000
#define MVDEC_MV		0x24000
#define MVDEC_PP		0x25000
#define MVDEC_HEVC_VLD		0x28000

#define MVDEC_MISC_IRQ_CFG	0xa4

#define MVDEC_MAX_WIDTH		1920
#define MVDEC_MAX_HEIGHT	1088
#define MVDEC_MIN_SIZE		64
#define MVDEC_MAX_RATE		500000000UL
#define MVDEC_TIMEOUT_MS	500
#define MVDEC_MAX_SLICES	64

struct mvdec_dev {
	struct v4l2_device v4l2_dev;
	struct media_device mdev;
	struct video_device vfd;
	struct v4l2_m2m_dev *m2m_dev;
	struct device *dev;
	void __iomem *base;
	void __iomem *larb;
	struct clk *vdec_clk;
	struct clk *larb_clk;
	struct clk *smi_clk;
	int irq;
	struct mutex lock;		/* serialises ioctls */
	struct delayed_work watchdog;
	struct mvdec_ctx *running;	/* context of the job in hardware */
};

struct mvdec_hevc_run {
	const struct v4l2_ctrl_hevc_sps *sps;
	const struct v4l2_ctrl_hevc_pps *pps;
	const struct v4l2_ctrl_hevc_slice_params *slices;
	unsigned int num_slices;
	const struct v4l2_ctrl_hevc_decode_params *decode;
	const struct v4l2_ctrl_hevc_scaling_matrix *scaling;
};

struct mvdec_h264_run {
	const struct v4l2_ctrl_h264_sps *sps;
	const struct v4l2_ctrl_h264_pps *pps;
	const struct v4l2_ctrl_h264_scaling_matrix *scaling;
	const struct v4l2_ctrl_h264_decode_params *decode;
};

/* Per-context working buffers a codec may need (mvdec_alloc_aux()). */
#define MVDEC_AUX_BUFS		5

struct mvdec_aux_buf {
	void *cpu;
	dma_addr_t dma;
	size_t size;
};

/* H.264 state kept across pictures (mt8163-vdec-h264.c). */
struct mvdec_h264_state {
	u32 reserved;
};

/* Per capture buffer: the collocated MV buffer the decoder needs. */
struct mvdec_mv_buf {
	void *cpu;
	dma_addr_t dma;
	size_t size;
};

/* Capture buffers the 5-bit HEVC slot ids can name (programmed as slot + 1). */
#define MVDEC_HEVC_SLOTS	17

/* HEVC state kept across pictures (mt8163-vdec-hevc.c). */
struct mvdec_hevc_state {
	u32 last_rps_count;		/* size of the last explicit slice RPS */
	u32 held;			/* capture buffers holding a picture */
	s32 poc[MVDEC_HEVC_SLOTS];	/* POC last decoded into each buffer */
};

struct mvdec_ctx {
	struct v4l2_fh fh;
	struct mvdec_dev *dev;
	struct v4l2_ctrl_handler hdl;
	struct mutex vb_mutex;		/* vb2 queue lock */
	struct v4l2_pix_format_mplane src_fmt;
	struct v4l2_pix_format_mplane dst_fmt;
	struct mvdec_mv_buf mv[VIDEO_MAX_FRAME];
	struct mvdec_hevc_state hevc;
	struct mvdec_h264_state h264;
	struct mvdec_aux_buf aux[MVDEC_AUX_BUFS];
};

static inline struct mvdec_ctx *fh_to_ctx(struct v4l2_fh *fh)
{
	return container_of(fh, struct mvdec_ctx, fh);
}

static inline u32 mvdec_read(struct mvdec_dev *vdev, u32 off)
{
	return readl(vdev->base + off);
}

static inline void mvdec_write(struct mvdec_dev *vdev, u32 off, u32 val)
{
	writel(val, vdev->base + off);
	/*
	 * The vendor HAL executes dsb sy after every register write.  The
	 * reset pulse and the VLD fetch trigger in particular need the
	 * store to have completed before the next access.
	 */
	mb();
}

/* mt8163-vdec-hevc.c */
size_t mvdec_hevc_mv_size(unsigned int width, unsigned int height);
int mvdec_hevc_run(struct mvdec_ctx *ctx, struct vb2_v4l2_buffer *src,
		   struct vb2_v4l2_buffer *dst, const struct mvdec_hevc_run *run);

/* mt8163-vdec-core.c */
int mvdec_alloc_aux(struct mvdec_ctx *ctx, unsigned int idx, size_t size);

/* mt8163-vdec-h264.c */
size_t mvdec_h264_mv_size(unsigned int width, unsigned int height);
int mvdec_h264_start(struct mvdec_ctx *ctx);
int mvdec_h264_run(struct mvdec_ctx *ctx, struct vb2_v4l2_buffer *src,
		   struct vb2_v4l2_buffer *dst, const struct mvdec_h264_run *run);

#endif /* _MT8163_VDEC_H */
