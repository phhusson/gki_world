/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * MediaTek registerless video decoder (VDEC), V4L2 stateless driver.
 * Supports MT6739 and MT8163 (H.264 and HEVC -> MM21).
 */

#ifndef _MTK_VDEC_H
#define _MTK_VDEC_H

#include <linux/clk.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-v4l2.h>

#define MVDEC_NAME		"mtk-vdec"

#define MVDEC_MISC_IRQ_CFG	0xa4
#define MVDEC_LARB_MMU_EN_8173	0xf00
#define MVDEC_LARB_MMU_EN_8167	0xfc0

#define MVDEC_MAX_CLKS		4
#define MVDEC_MAX_WIDTH		1920
#define MVDEC_MAX_HEIGHT	1088
#define MVDEC_MIN_SIZE		64
#define MVDEC_TIMEOUT_MS	500
#define MVDEC_MAX_SLICES	64

struct mvdec_h264_reset_cfg {
	u32 misc_c8;
	u32 misc_cc;
	u32 misc_178;
	u32 misc_04;
	u32 misc_160;
	u32 avld_280;
	u32 post_reset_us;
	bool gcon_reset;
	bool gcon_18;
	bool vld_ec_bit28;
};

struct mvdec_hevc_reset_cfg {
	u32 misc_c8;
	u32 misc_cc;
	u32 misc_178;
	u32 misc_04;
	bool gcon_18;
};

struct mvdec_soc_data {
	const char *card;
	phys_addr_t win_base;
	size_t win_size;
	phys_addr_t larb_base;

	/* Offsets of register blocks inside the VDEC window. */
	u32 off_gcon;
	u32 off_misc;
	u32 off_vld;
	u32 off_vld_top;
	u32 off_mc;
	u32 off_avc_vld;
	u32 off_mv;
	u32 off_pp;
	u32 off_hevc_vld;

	unsigned long max_rate;
	const char *const *clk_names;
	unsigned int num_clks;

	bool has_vcodec_sel;		/* MT6739 shared VDEC/VENC GCON+0x20 mux */
	bool has_mt6739_smi;		/* MT6739 per-port LARB1 + SMI + MMSYS init */

	struct mvdec_h264_reset_cfg h264;
	struct mvdec_hevc_reset_cfg hevc;
};

#define MVDEC_GCON(v)		((v)->soc->off_gcon)
#define MVDEC_MISC(v)		((v)->soc->off_misc)
#define MVDEC_VLD(v)		((v)->soc->off_vld)
#define MVDEC_VLD_TOP(v)	((v)->soc->off_vld_top)
#define MVDEC_MC(v)		((v)->soc->off_mc)
#define MVDEC_AVC_VLD(v)	((v)->soc->off_avc_vld)
#define MVDEC_MV(v)		((v)->soc->off_mv)
#define MVDEC_PP(v)		((v)->soc->off_pp)
#define MVDEC_HEVC_VLD(v)	((v)->soc->off_hevc_vld)

struct mvdec_dev {
	struct v4l2_device v4l2_dev;
	struct media_device mdev;
	struct video_device vfd;
	struct v4l2_m2m_dev *m2m_dev;
	struct device *dev;
	const struct mvdec_soc_data *soc;
	void __iomem *base;
	void __iomem *larb;
	void __iomem *mmsys;
	void __iomem *smi_common;
	struct clk *clks[MVDEC_MAX_CLKS];
	struct clk *vdec_clk;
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

/* H.264 state kept across pictures (mtk-vdec-h264.c). */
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

/* HEVC state kept across pictures (mtk-vdec-hevc.c). */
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

/* mtk-vdec-core.c */
int mvdec_alloc_aux(struct mvdec_ctx *ctx, unsigned int idx, size_t size);
int mvdec_lockhw(struct mvdec_dev *vdev);

/* mtk-vdec-hevc.c */
size_t mvdec_hevc_mv_size(unsigned int width, unsigned int height);
int mvdec_hevc_run(struct mvdec_ctx *ctx, struct vb2_v4l2_buffer *src,
		   struct vb2_v4l2_buffer *dst, const struct mvdec_hevc_run *run);

/* mtk-vdec-h264.c */
size_t mvdec_h264_mv_size(unsigned int width, unsigned int height);
int mvdec_h264_start(struct mvdec_ctx *ctx);
int mvdec_h264_run(struct mvdec_ctx *ctx, struct vb2_v4l2_buffer *src,
		   struct vb2_v4l2_buffer *dst, const struct mvdec_h264_run *run);

#endif /* _MTK_VDEC_H */
