// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos9820 CSIS (MIPI CSI-2 receiver) - bring-up driver.
 *
 * This powers CSIS0 through PD_ISPPRE, brings the m4s4 D-PHY out of
 * isolation/reset, programs the v5.2 receiver for 4-lane RAW10 and drives
 * the VCDMA into a contiguous buffer.  A V4L2 subdev with a sink and a
 * source pad is registered; a sysfs interface is used to start/stop the
 * receiver and inspect the captured data while the media graph is built.
 *
 * The register programming follows the vendor
 * fimc-is2/sensor/csi2/fimc-is-hw-csi-v5_2.c and the m4s4 D-PHY tables
 * from drivers/phy/samsung/phy-exynos-mipi.c (GPL-2.0).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/sysfs.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>
#include <media/v4l2-subdev.h>

/* CSIS core */
#define CSIS_REG_VERSION		0x0000
#define CSIS_REG_CMN_CTRL		0x0004
#define CSIS_REG_INT_MSK0		0x0010
#define CSIS_REG_INT_SRC0		0x0014
#define CSIS_REG_INT_MSK1		0x0018
#define CSIS_REG_INT_SRC1		0x001c
#define CSIS_REG_ISP_CONFIG_CH0		0x0040
#define CSIS_REG_ISP_RESOL_CH0		0x0044
#define CSIS_REG_ISP_CONFIG_CH(n)	(CSIS_REG_ISP_CONFIG_CH0 + 0x10 * (n))
#define CSIS_REG_ISP_RESOL_CH(n)	(CSIS_REG_ISP_RESOL_CH0 + 0x10 * (n))
#define CSIS_REG_FRM_CNT_CH0		0x0100
#define CSIS_REG_DEBUG_OPTION		0x0500
#define CSIS_REG_PHY_STATUS		0x0700
#define CSIS_REG_PHY_CMN_CTRL		0x0704

/* CSIS core fields */
#define CSIS_CMN_CSI_EN			BIT(0)
#define CSIS_CMN_SW_RESET		BIT(1)
#define CSIS_CMN_LANE_NUMBER(v)		((v) << 8)
#define CSIS_CMN_LANE_MASK		(0x3 << 8)
#define CSIS_CMN_INTERLEAVE(v)		((v) << 10)
#define CSIS_CMN_INTERLEAVE_MASK	(0x3 << 10)
#define CSIS_CMN_UPDATE_SHADOW(v)	((v) << 16)
#define CSIS_CMN_UPDATE_SHADOW_MASK	(0xf << 16)
#define CSIS_CMN_PHY_SEL		BIT(21)

#define CSIS_PHY_ENABLE_CLK		BIT(0)
#define CSIS_PHY_ENABLE_DAT(v)		((v) << 1)
#define CSIS_PHY_ENABLE_DAT_MASK	(0xf << 1)

/*
 * CSIS_ISP_CONFIG_CHx fields (vendor fimc-is-hw-csi-v5_2.h).
 * The S5K3J1 sends VC0 (image RAW10 3648x2736), VC1 (PDAF RAW10
 * 3648x684, quad pixel layout for PD_MOD3), and VC2/VC3 embedded data.
 */
#define CSIS_ISP_CFG_VC(v)		((v) & 0x3)
#define CSIS_ISP_CFG_FMT(v)		(((v) & 0x3f) << 2)
#define CSIS_ISP_CFG_POTF_ONLY		BIT(11)
#define CSIS_ISP_CFG_PIXEL_MODE(v)	(((v) & 0x3) << 12)
#define CSIS_ISP_PIXEL_MODE_SINGLE	0
#define CSIS_ISP_PIXEL_MODE_DUAL	1
#define CSIS_ISP_PIXEL_MODE_QUAD	2

/* CSIS_CMN_CTRL interleave modes (same encoding as fimc-is-hw.h). */
#define CSIS_MODE_CH0_ONLY		0
#define CSIS_MODE_VC_ONLY		2

#define CSIS_HW_FORMAT_RAW10		0x2b
#define CSIS_HW_FORMAT_UNKNOWN		0x3f

/*
 * Mask error bits to avoid storms on unconfigured VCs.  In OTF mode unmask
 * VC0 frame-start (bit 24) so the FIMC-IS sensor/group layer receives VSYNC
 * notifications to pump queued shots into 3AA.
 */
#define CSIS_INT_FS_CH0			BIT(24)
#define CSIS_INT_MASK0			0x00000000
#define CSIS_INT_MASK1			0x00000000

/* VCDMA (per virtual channel) */
#define VCDMA_REG_CTRL			0x0000
#define VCDMA_REG_FMT			0x0004
#define VCDMA_REG_ADDR1			0x0010
#define VCDMA_REG_ACT_CTRL		0x0090
#define VCDMA_REG_RESOL			0x00a4
#define VCDMA_REG_FCNTSEQ		0x00b0
#define VCDMA_REG_FCNTSEQ_STAT		0x00b4

#define VCDMA_CTRL_ENABLE		BIT(0)
#define VCDMA_CTRL_UPDT_PTR_EN		BIT(1)

/* VCDMA common */
#define VCDMA_CMN_REG_DATA_CTRL		0x0000
#define VCDMA_CMN_REG_INT_MASK		0x0004
#define VCDMA_CMN_REG_INT_SRC		0x0008
#define VCDMA_CMN_REG_CTRL		0x0014
#define VCDMA_CMN_REG_OTF_FORMAT	0x001c
#define VCDMA_CMN_INT_MASK		0x00f11f00

/* CSIS common DMA */
#define CSIS_DMA_REG_ARB_PRI		0x0000
#define CSIS_DMA_REG_CTRL		0x0008
#define CSIS_DMA_REG_SRAM_SPLIT		0x000c
#define CSIS_DMA_REG_MATRIX		0x0010

/* PHY (m4s4 top, base 0x19160b00) */
#define CSIS_PHY_SC_GNR_CON0		0x0000
#define CSIS_PHY_SC_GNR_CON1		0x0004
#define CSIS_PHY_SC_ANA_CON0		0x0008
#define CSIS_PHY_SC_ANA_CON1		0x000c
#define CSIS_PHY_SC_ANA_CON2		0x0010
#define CSIS_PHY_SC_ANA_CON3		0x0014
#define CSIS_PHY_SC_TIME_CON0		0x0030

#define CSIS_PHY_SD_GNR_CON0		0x0000
#define CSIS_PHY_SD_GNR_CON1		0x0004
#define CSIS_PHY_SD_ANA_CON0		0x0008
#define CSIS_PHY_SD_ANA_CON1		0x000c
#define CSIS_PHY_SD_ANA_CON2		0x0010
#define CSIS_PHY_SD_ANA_CON3		0x0014
#define CSIS_PHY_SD_ANA_CON7		0x0024
#define CSIS_PHY_SD_TIME_CON0		0x0030
#define CSIS_PHY_SD_TIME_CON1		0x0034
#define CSIS_PHY_SD_DESKEW_CON0		0x0040
#define CSIS_PHY_SD_DESKEW_CON4		0x0050
#define CSIS_PHY_SD_LANE_STRIDE		0x0100

/* PMU / ISPPRE sysreg */
#define CSIS_PMU_ISO_OFFSET		0x70c
#define CSIS_PMU_ISO_BYPASS		BIT(0)

#define CSIS_DEFAULT_MBUS		MEDIA_BUS_FMT_SGRBG10_1X10
#define CSIS_DEFAULT_WIDTH		3648
#define CSIS_DEFAULT_HEIGHT		2736
#define CSIS_DEFAULT_LANES		4
#define CSIS_DEFAULT_SPEED		1807
#define CSIS_DEFAULT_SETTLE		9

/*
 * The RAW10 frame is at most width * height * 2 bytes in the 16-bit
 * container, so leave enough room even if the DMA unpacks it.
 */
#define CSIS_BUF_SIZE			(CSIS_DEFAULT_WIDTH * CSIS_DEFAULT_HEIGHT * 2)

static bool otf;
module_param(otf, bool, 0644);
MODULE_PARM_DESC(otf, "Route the CSIS output OTF to the ISP (VCDMA off)");

struct exynos_csis {
	struct device *dev;
	void __iomem *csi;
	void __iomem *phy;
	void __iomem *vcdma;
	void __iomem *vcdma_cmn;
	void __iomem *dma;
	struct regmap *pmu;
	struct regmap *isppre;
	struct clk *bus_clk;
	struct clk *cis_clk;
	struct v4l2_subdev sd;
	struct media_pad pads[2];
	struct mutex lock;
	u32 version;
	u32 frames;
	u32 irq_frames;
	atomic_t fcount;
	spinlock_t cb_lock;
	void (*vsync_cb)(void *ctx, u32 fcount);
	void *vsync_ctx;
	u32 pmu_iso_offset;
	u32 phy_reset_bit;
	u32 csi_ch;
	u32 cfg_width;
	u32 cfg_height;
	u32 cfg_vc1_height;
	u32 cfg_speed;
	bool streaming;

	void *buf;
	dma_addr_t buf_phys;
	size_t buf_size;
};

static inline u32 csis_read(struct exynos_csis *csis, u32 reg)
{
	return readl(csis->csi + reg);
}

static inline void csis_write(struct exynos_csis *csis, u32 reg, u32 val)
{
	writel(val, csis->csi + reg);
}

static inline u32 csis_update(struct exynos_csis *csis, u32 reg, u32 mask,
			      u32 val)
{
	u32 v = csis_read(csis, reg);

	v = (v & ~mask) | (val & mask);
	csis_write(csis, reg, v);
	return v;
}

static inline void csis_phy_write(struct exynos_csis *csis, u32 reg, u32 val)
{
	writel(val, csis->phy + reg);
}

static int exynos_csis_phy_power(struct exynos_csis *csis, bool on)
{
	if (!csis->pmu || !csis->isppre)
		return -ENODEV;

	if (on) {
		/* De-isolate the PHY, then pulse its reset. */
		regmap_update_bits(csis->pmu, csis->pmu_iso_offset,
				   CSIS_PMU_ISO_BYPASS, CSIS_PMU_ISO_BYPASS);
		regmap_update_bits(csis->isppre, 0, BIT(csis->phy_reset_bit), 0);
		udelay(10);
		regmap_update_bits(csis->isppre, 0, BIT(csis->phy_reset_bit),
				   BIT(csis->phy_reset_bit));
	} else {
		/*
		 * Keep PMU isolation bypassed: 0x70c is shared with the
		 * display DSIM0 D-PHY and 0x730 is shared between CSIS1/CSIS2.
		 */
		regmap_update_bits(csis->isppre, 0, BIT(csis->phy_reset_bit), 0);
	}

	dev_dbg(csis->dev, "PHY %s (isppre=%d)\n", on ? "on" : "off", on);
	return 0;
}

/*
 * m4s4 D-PHY programming, equivalent to the vendor
 * __set_phy_cfg_0502_0002_dphy() for a 0xDC (m4s4 top) PHY.
 */
static void exynos_csis_phy_config(struct exynos_csis *csis, u32 lanes,
				   u32 speed, u32 settle)
{
	u32 settle_clk_sel = 1;
	u32 skew_delay_sel = 0;
	u32 skew_cal_en = 0;
	u32 lane, i;
	u32 v;

	if (speed >= 1500) {
		settle_clk_sel = 0;
		skew_cal_en = 1;
	}

	if (speed >= 1500 && speed < 4000) {
		if (speed >= 3000)
			skew_delay_sel = 1;
		else if (speed >= 2000)
			skew_delay_sel = 2;
		else
			skew_delay_sel = 3;
	}

	/* Clock lane. */
	csis_phy_write(csis, CSIS_PHY_SC_GNR_CON0, 0x00000001);
	csis_phy_write(csis, CSIS_PHY_SC_GNR_CON1, 0x00001450);
	csis_phy_write(csis, CSIS_PHY_SC_ANA_CON0,
		       speed > 4500 ? 0x00000000 : 0x00000004);
	csis_phy_write(csis, CSIS_PHY_SC_ANA_CON1,
		       speed > 4500 ? 0x00008000 : 0x00009000);
	csis_phy_write(csis, CSIS_PHY_SC_ANA_CON2, 0x00000005);
	csis_phy_write(csis, CSIS_PHY_SC_ANA_CON3, 0x00000600);
	csis_phy_write(csis, CSIS_PHY_SC_TIME_CON0, 0x00000301);

	/* Data lanes (zero-based). */
	for (i = 0; i < lanes; i++) {
		lane = CSIS_PHY_SD_LANE_STRIDE * (i + 1);

		csis_phy_write(csis, lane + CSIS_PHY_SD_GNR_CON0, 0x00000001);
		csis_phy_write(csis, lane + CSIS_PHY_SD_GNR_CON1, 0x00001450);
		csis_phy_write(csis, lane + CSIS_PHY_SD_ANA_CON0,
			       speed > 4500 ? 0x00000000 : 0x00000004);
		csis_phy_write(csis, lane + CSIS_PHY_SD_ANA_CON1,
			       speed > 4500 ? 0x00008260 :
			       speed == 4500 ? 0x00009260 : 0x00009000);
		v = 0x00000005;
		v |= (skew_delay_sel & 0x3) << 8;
		csis_phy_write(csis, lane + CSIS_PHY_SD_ANA_CON2, v);
		csis_phy_write(csis, lane + CSIS_PHY_SD_ANA_CON3, 0x00000600);

		/* The top m4s4 PHY is a DC combo for lanes 0..2. */
		if (i < 3)
			csis_phy_write(csis, lane + CSIS_PHY_SD_ANA_CON7,
				       0x00000040);

		v = settle & 0xff;
		if (settle_clk_sel)
			v |= BIT(8);
		csis_phy_write(csis, lane + CSIS_PHY_SD_TIME_CON0, v);
		csis_phy_write(csis, lane + CSIS_PHY_SD_TIME_CON1, 0x00000003);
		csis_phy_write(csis, lane + CSIS_PHY_SD_DESKEW_CON0,
			       skew_cal_en);
		csis_phy_write(csis, lane + CSIS_PHY_SD_DESKEW_CON4, 0x0000081a);
	}
}

static int exynos_csis_reset(struct exynos_csis *csis)
{
	int i;

	csis_update(csis, CSIS_REG_CMN_CTRL, CSIS_CMN_SW_RESET,
		    CSIS_CMN_SW_RESET);
	for (i = 0; i < 10; i++) {
		udelay(10);
		if (!(csis_read(csis, CSIS_REG_CMN_CTRL) & CSIS_CMN_SW_RESET))
			return 0;
	}

	return -ETIMEDOUT;
}

static int exynos_csis_start(struct exynos_csis *csis)
{
	int ret;

	if (csis->streaming)
		return 0;

	if (!otf && !csis->buf) {
		csis->buf_size = CSIS_BUF_SIZE;
		csis->buf = dma_alloc_attrs(csis->dev, csis->buf_size,
					    &csis->buf_phys, GFP_KERNEL,
					    DMA_ATTR_FORCE_CONTIGUOUS);
		if (!csis->buf)
			return -ENOMEM;
		dev_info(csis->dev, "capture buffer %zu bytes at %pad\n",
			 csis->buf_size, &csis->buf_phys);
	}

	ret = pm_runtime_resume_and_get(csis->dev);
	if (ret < 0)
		return ret;

	ret = exynos_csis_phy_power(csis, true);
	if (ret) {
		pm_runtime_put_sync(csis->dev);
		return ret;
	}

	u32 width = csis->cfg_width ? csis->cfg_width : CSIS_DEFAULT_WIDTH;
	u32 height = csis->cfg_height ? csis->cfg_height : CSIS_DEFAULT_HEIGHT;
	u32 vc1_h = csis->cfg_vc1_height;
	u32 speed = csis->cfg_speed ? csis->cfg_speed : CSIS_DEFAULT_SPEED;

	exynos_csis_phy_config(csis, CSIS_DEFAULT_LANES, speed,
			       CSIS_DEFAULT_SETTLE);

	/* Bring the receiver out of reset before programming it. */
	ret = exynos_csis_reset(csis);
	if (ret) {
		exynos_csis_phy_power(csis, false);
		pm_runtime_put_sync(csis->dev);
		return ret;
	}

	/* Mask the supported interrupt sources. */
	csis_write(csis, CSIS_REG_INT_MSK0, otf ? CSIS_INT_FS_CH0 : CSIS_INT_MASK0);
	csis_write(csis, CSIS_REG_INT_MSK1, CSIS_INT_MASK1);

	/*
	 * Program all virtual channels the way the vendor csi_hw_s_config()
	 * does; the per-VC ISP_CONFIG[VC] register is at 0x40 + 0x10*VC.
	 */
	struct {
		u32 hwformat;
		u32 width;
		u32 height;
		u32 pixel_mode;
	} vc_cfg[4] = {
		{ CSIS_HW_FORMAT_RAW10, width, height, CSIS_ISP_PIXEL_MODE_DUAL },
		{ vc1_h ? CSIS_HW_FORMAT_RAW10 : CSIS_HW_FORMAT_UNKNOWN,
		  vc1_h ? width : 0, vc1_h, CSIS_ISP_PIXEL_MODE_QUAD },
		{ CSIS_HW_FORMAT_UNKNOWN, 0, 0, CSIS_ISP_PIXEL_MODE_DUAL },
		{ CSIS_HW_FORMAT_UNKNOWN, 0, 0, CSIS_ISP_PIXEL_MODE_DUAL },
	};
	u32 vc;

	dev_info(csis->dev, "ch%u start %ux%u (vc1_h=%u speed=%u otf=%d)\n",
		 csis->csi_ch, width, height, vc1_h, speed, otf);

	/* 4 data lanes, VC interleave, single VC, D-PHY, disabled until the end. */
	csis_update(csis, CSIS_REG_CMN_CTRL,
		    CSIS_CMN_LANE_MASK | CSIS_CMN_INTERLEAVE_MASK |
		    CSIS_CMN_PHY_SEL | CSIS_CMN_CSI_EN,
		    CSIS_CMN_LANE_NUMBER(CSIS_DEFAULT_LANES - 1) |
		    CSIS_CMN_INTERLEAVE(CSIS_MODE_VC_ONLY));

	csis_write(csis, CSIS_REG_DEBUG_OPTION, 0x1);
	csis_update(csis, CSIS_REG_PHY_CMN_CTRL, CSIS_PHY_ENABLE_DAT_MASK,
		    CSIS_PHY_ENABLE_DAT(0xf));

	/*
	 * ISP_CONFIG_CHx: VC id, data format, no decompression.  Vendor
	 * csi_hw_s_config() clears POTF_ONLY (bit 11) for RAW10 OTF to PDP/3AA
	 * (POTF_ONLY=1 is parallel/YUV mode and blocks OTF pixel delivery to
	 * PDP/3AA; keep it only for standalone non-OTF VCDMA capture).
	 */
	for (vc = 0; vc < ARRAY_SIZE(vc_cfg); vc++) {
		u32 cfg = CSIS_ISP_CFG_VC(vc) |
			  CSIS_ISP_CFG_FMT(vc_cfg[vc].hwformat) |
			  CSIS_ISP_CFG_PIXEL_MODE(vc_cfg[vc].pixel_mode);

		if (!otf)
			cfg |= CSIS_ISP_CFG_POTF_ONLY;
		csis_write(csis, CSIS_REG_ISP_CONFIG_CH(vc), cfg);
		csis_write(csis, CSIS_REG_ISP_RESOL_CH(vc),
			   (vc_cfg[vc].height << 16) | vc_cfg[vc].width);
	}

	if (!otf) {
		/* VCDMA: 2D, legacy RAW10, one contiguous frame buffer. */
		writel(0, csis->vcdma + VCDMA_REG_FMT);
		writel(CSIS_DEFAULT_WIDTH, csis->vcdma + VCDMA_REG_RESOL);
		writel(0, csis->vcdma + VCDMA_REG_FCNTSEQ);
		writel(lower_32_bits(csis->buf_phys),
		       csis->vcdma + VCDMA_REG_ADDR1);
		writel(BIT(0), csis->vcdma + VCDMA_REG_FCNTSEQ);
		writel(VCDMA_CTRL_ENABLE | VCDMA_CTRL_UPDT_PTR_EN,
		       csis->vcdma + VCDMA_REG_CTRL);
	} else {
		dev_info(csis->dev, "OTF output to the ISP (VCDMA disabled)\n");
	}

	/* VCDMA common: OTF path, RAW10. */
	writel(0, csis->vcdma_cmn + VCDMA_CMN_REG_DATA_CTRL);
	writel(0, csis->vcdma_cmn + VCDMA_CMN_REG_OTF_FORMAT);
	writel(VCDMA_CMN_INT_MASK, csis->vcdma_cmn + VCDMA_CMN_REG_INT_MASK);

	/* Common CSIS DMA arbitration/SRAM. */
	writel(0x6, csis->dma + CSIS_DMA_REG_ARB_PRI);
	writel(readl(csis->dma + CSIS_DMA_REG_CTRL) | BIT(1),
	       csis->dma + CSIS_DMA_REG_CTRL);
	writel(0x04800480, csis->dma + CSIS_DMA_REG_SRAM_SPLIT);
	writel(0, csis->dma + CSIS_DMA_REG_MATRIX);

	/* PHY clock on, then enable the receiver. */
	csis_update(csis, CSIS_REG_PHY_CMN_CTRL, CSIS_PHY_ENABLE_CLK,
		    CSIS_PHY_ENABLE_CLK);
	csis_update(csis, CSIS_REG_CMN_CTRL,
		    CSIS_CMN_UPDATE_SHADOW_MASK | CSIS_CMN_PHY_SEL |
		    CSIS_CMN_CSI_EN,
		    CSIS_CMN_UPDATE_SHADOW(0xf) | CSIS_CMN_CSI_EN);

	csis->frames = 0;
	csis->irq_frames = 0;
	atomic_set(&csis->fcount, 0);
	csis->streaming = true;
	return 0;
}

static void exynos_csis_stop(struct exynos_csis *csis)
{
	u32 v;

	if (!csis->streaming)
		return;

	csis_write(csis, CSIS_REG_INT_MSK0, 0);
	csis_update(csis, CSIS_REG_CMN_CTRL, CSIS_CMN_CSI_EN, 0);

	v = readl(csis->vcdma + VCDMA_REG_CTRL);
	v &= ~(VCDMA_CTRL_ENABLE | VCDMA_CTRL_UPDT_PTR_EN);
	writel(v, csis->vcdma + VCDMA_REG_CTRL);

	csis_update(csis, CSIS_REG_PHY_CMN_CTRL,
		    CSIS_PHY_ENABLE_CLK | CSIS_PHY_ENABLE_DAT_MASK, 0);

	exynos_csis_phy_power(csis, false);
	csis->streaming = false;
	pm_runtime_put_sync(csis->dev);
}

static irqreturn_t exynos_csis_irq(int irq, void *data)
{
	struct exynos_csis *csis = data;
	u32 src0, src1;

	src0 = csis_read(csis, CSIS_REG_INT_SRC0);
	src1 = csis_read(csis, CSIS_REG_INT_SRC1);
	if (src0)
		csis_write(csis, CSIS_REG_INT_SRC0, src0);
	if (src1)
		csis_write(csis, CSIS_REG_INT_SRC1, src1);

	csis->irq_frames++;
	if (src0 & CSIS_INT_FS_CH0) {
		u32 fc = (u32)atomic_inc_return(&csis->fcount);
		void (*cb)(void *ctx, u32 fcount);
		void *ctx;
		unsigned long flags;

		spin_lock_irqsave(&csis->cb_lock, flags);
		cb = csis->vsync_cb;
		ctx = csis->vsync_ctx;
		spin_unlock_irqrestore(&csis->cb_lock, flags);
		if (cb)
			cb(ctx, fc);
	}
	dev_dbg(csis->dev, "CSIS irq src0=0x%08x src1=0x%08x\n", src0, src1);

	return IRQ_HANDLED;
}

static int exynos_csis_enum_mbus_code(struct v4l2_subdev *sd,
				      struct v4l2_subdev_state *state,
				      struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = CSIS_DEFAULT_MBUS;
	return 0;
}

static int exynos_csis_enum_frame_size(struct v4l2_subdev *sd,
				       struct v4l2_subdev_state *state,
				       struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index > 0 || fse->code != CSIS_DEFAULT_MBUS)
		return -EINVAL;

	fse->min_width = CSIS_DEFAULT_WIDTH;
	fse->max_width = CSIS_DEFAULT_WIDTH;
	fse->min_height = CSIS_DEFAULT_HEIGHT;
	fse->max_height = CSIS_DEFAULT_HEIGHT;
	return 0;
}

static int exynos_csis_set_fmt(struct v4l2_subdev *sd,
			       struct v4l2_subdev_state *state,
			       struct v4l2_subdev_format *format)
{
	struct v4l2_mbus_framefmt *fmt;

	if (format->pad > 1)
		return -EINVAL;

	fmt = v4l2_subdev_state_get_format(state, format->pad);
	if (!fmt)
		return -EINVAL;

	format->format.code = CSIS_DEFAULT_MBUS;
	format->format.width = CSIS_DEFAULT_WIDTH;
	format->format.height = CSIS_DEFAULT_HEIGHT;
	format->format.field = V4L2_FIELD_NONE;
	format->format.colorspace = V4L2_COLORSPACE_RAW;
	*fmt = format->format;
	return 0;
}

static int exynos_csis_init_state(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *fmt;
	int i;

	for (i = 0; i < 2; i++) {
		fmt = v4l2_subdev_state_get_format(state, i);
		if (!fmt)
			return -EINVAL;
		*fmt = (struct v4l2_mbus_framefmt) {
			.width = CSIS_DEFAULT_WIDTH,
			.height = CSIS_DEFAULT_HEIGHT,
			.code = CSIS_DEFAULT_MBUS,
			.field = V4L2_FIELD_NONE,
			.colorspace = V4L2_COLORSPACE_RAW,
		};
	}
	return 0;
}

static int exynos_csis_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct exynos_csis *csis = container_of(sd, struct exynos_csis, sd);
	int ret = 0;

	mutex_lock(&csis->lock);
	if (enable)
		ret = exynos_csis_start(csis);
	else
		exynos_csis_stop(csis);
	mutex_unlock(&csis->lock);

	return ret;
}

static const struct v4l2_subdev_video_ops exynos_csis_video_ops = {
	.s_stream = exynos_csis_s_stream,
};

static const struct v4l2_subdev_pad_ops exynos_csis_pad_ops = {
	.enum_mbus_code = exynos_csis_enum_mbus_code,
	.enum_frame_size = exynos_csis_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = exynos_csis_set_fmt,
};

static int exynos_csis_sd_init(struct v4l2_subdev *sd, u32 val)
{
	return 0;
}

static int exynos_csis_sd_s_power(struct v4l2_subdev *sd, int on)
{
	return 0;
}

static const struct v4l2_subdev_core_ops exynos_csis_core_ops = {
	.init = exynos_csis_sd_init,
	.s_power = exynos_csis_sd_s_power,
};

static const struct v4l2_subdev_ops exynos_csis_subdev_ops = {
	.core = &exynos_csis_core_ops,
	.video = &exynos_csis_video_ops,
	.pad = &exynos_csis_pad_ops,
};

static const struct v4l2_subdev_internal_ops exynos_csis_internal_ops = {
	.init_state = exynos_csis_init_state,
};

static const struct media_entity_operations exynos_csis_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static ssize_t stream_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", csis->streaming);
}

static ssize_t stream_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;

	mutex_lock(&csis->lock);
	if (on)
		ret = exynos_csis_start(csis);
	else
		exynos_csis_stop(csis);
	mutex_unlock(&csis->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(stream);

static ssize_t frames_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);
	u32 hw = csis->streaming ? csis_read(csis, CSIS_REG_FRM_CNT_CH0) : 0;
	u32 dma = csis->streaming ?
		readl(csis->vcdma + VCDMA_REG_FCNTSEQ_STAT) : 0;

	return sysfs_emit(buf, "irq=%u hw=%u hw1=%u hw2=%u hw3=%u dma=0x%08x\n",
			  csis->irq_frames, hw,
			  csis->streaming ? csis_read(csis, CSIS_REG_FRM_CNT_CH0 + 4) : 0,
			  csis->streaming ? csis_read(csis, CSIS_REG_FRM_CNT_CH0 + 8) : 0,
			  csis->streaming ? csis_read(csis, CSIS_REG_FRM_CNT_CH0 + 12) : 0,
			  dma);
}
static DEVICE_ATTR_RO(frames);

static ssize_t regs_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);
	int pos = 0, ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return ret;

	pos += sysfs_emit_at(buf, pos,
			     "version=0x%08x cmn=0x%08x phy=0x%08x\n",
			     csis->version, csis_read(csis, CSIS_REG_CMN_CTRL),
			     csis_read(csis, CSIS_REG_PHY_CMN_CTRL));
	pos += sysfs_emit_at(buf, pos,
			     "phy_status=0x%08x config=0x%08x resol=0x%08x\n",
			     csis_read(csis, CSIS_REG_PHY_STATUS),
			     csis_read(csis, CSIS_REG_ISP_CONFIG_CH0),
			     csis_read(csis, CSIS_REG_ISP_RESOL_CH0));
	pos += sysfs_emit_at(buf, pos,
			     "vc1=0x%08x/%#x vc2=0x%08x/%#x vc3=0x%08x/%#x\n",
			     csis_read(csis, CSIS_REG_ISP_CONFIG_CH(1)),
			     csis_read(csis, CSIS_REG_ISP_RESOL_CH(1)),
			     csis_read(csis, CSIS_REG_ISP_CONFIG_CH(2)),
			     csis_read(csis, CSIS_REG_ISP_RESOL_CH(2)),
			     csis_read(csis, CSIS_REG_ISP_CONFIG_CH(3)),
			     csis_read(csis, CSIS_REG_ISP_RESOL_CH(3)));
	pos += sysfs_emit_at(buf, pos,
			     "int_src0=0x%08x int_src1=0x%08x\n",
			     csis_read(csis, CSIS_REG_INT_SRC0),
			     csis_read(csis, CSIS_REG_INT_SRC1));
	pos += sysfs_emit_at(buf, pos,
			     "vcdma_fmt=0x%08x ctrl=0x%08x stat=0x%08x\n",
			     readl(csis->vcdma + VCDMA_REG_FMT),
			     readl(csis->vcdma + VCDMA_REG_CTRL),
			     readl(csis->vcdma + VCDMA_REG_FCNTSEQ_STAT));
	pos += sysfs_emit_at(buf, pos,
			     "dma_ctrl=0x%08x split=0x%08x\n",
			     readl(csis->dma + CSIS_DMA_REG_CTRL),
			     readl(csis->dma + CSIS_DMA_REG_SRAM_SPLIT));

	pm_runtime_put_sync(dev);
	return pos;
}
static DEVICE_ATTR_RO(regs);

static ssize_t buf_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);
	u8 *p;
	size_t i, n;
	unsigned long nonzero = 0;
	unsigned long min = 0xff, max = 0;
	int pos = 0;

	if (!csis->buf)
		return sysfs_emit(buf, "no buffer\n");

	p = csis->buf;
	for (i = 0; i < csis->buf_size; i++) {
		if (p[i])
			nonzero++;
		if (p[i] < min)
			min = p[i];
		if (p[i] > max)
			max = p[i];
	}

	pos += sysfs_emit_at(buf, pos,
			     "size=%zu nonzero=%lu min=0x%02lx max=0x%02lx\n",
			     csis->buf_size, nonzero, min, max);
	pos += sysfs_emit_at(buf, pos, "dma_phys=%pad\n", &csis->buf_phys);

	/* First 256 bytes as a hex dump. */
	n = min_t(size_t, csis->buf_size, 256);
	for (i = 0; i < n; i += 16) {
		int j;

		pos += sysfs_emit_at(buf, pos, "%04zx:", i);
		for (j = 0; j < 16 && i + j < n; j++)
			pos += sysfs_emit_at(buf, pos, " %02x", p[i + j]);
		pos += sysfs_emit_at(buf, pos, "\n");
	}

	return pos;
}
static DEVICE_ATTR_RO(buf);

static ssize_t fill_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);
	unsigned long val;
	int ret;

	ret = kstrtoul(buf, 0, &val);
	if (ret)
		return ret;

	if (!csis->buf)
		return -ENODEV;

	memset(csis->buf, val & 0xff, csis->buf_size);
	return count;
}
static DEVICE_ATTR_WO(fill);

static struct attribute *exynos_csis_attrs[] = {
	&dev_attr_stream.attr,
	&dev_attr_frames.attr,
	&dev_attr_regs.attr,
	&dev_attr_buf.attr,
	&dev_attr_fill.attr,
	NULL,
};

static const struct attribute_group exynos_csis_attr_group = {
	.attrs = exynos_csis_attrs,
};

static int exynos_csis_runtime_resume(struct device *dev)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);

	if (csis->cis_clk)
		return clk_prepare_enable(csis->cis_clk);
	return 0;
}

static int exynos_csis_runtime_suspend(struct device *dev)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);

	if (csis->cis_clk)
		clk_disable_unprepare(csis->cis_clk);
	return 0;
}

static const struct dev_pm_ops exynos_csis_pm_ops = {
	RUNTIME_PM_OPS(exynos_csis_runtime_suspend, exynos_csis_runtime_resume,
		       NULL)
};

#define EXYNOS_CSIS_MAX_CH 5
static struct exynos_csis *exynos_csis_instances[EXYNOS_CSIS_MAX_CH];
static struct exynos_csis *exynos_csis_active;

static int exynos_csis_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos_csis *csis;
	struct resource *res;
	int irq, ret;

	csis = devm_kzalloc(dev, sizeof(*csis), GFP_KERNEL);
	if (!csis)
		return -ENOMEM;

	csis->dev = dev;
	mutex_init(&csis->lock);
	spin_lock_init(&csis->cb_lock);

	csis->csi = devm_platform_ioremap_resource_byname(pdev, "csi");
	if (IS_ERR(csis->csi))
		return PTR_ERR(csis->csi);

	csis->phy = devm_platform_ioremap_resource_byname(pdev, "phy");
	if (IS_ERR(csis->phy))
		return PTR_ERR(csis->phy);

	csis->vcdma = devm_platform_ioremap_resource_byname(pdev, "vcdma");
	if (IS_ERR(csis->vcdma))
		return PTR_ERR(csis->vcdma);

	csis->vcdma_cmn = devm_platform_ioremap_resource_byname(pdev, "vcdma_cmn");
	if (IS_ERR(csis->vcdma_cmn))
		return PTR_ERR(csis->vcdma_cmn);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "dma");
	if (!res)
		return -EINVAL;
	csis->dma = devm_ioremap(dev, res->start, resource_size(res));
	if (!csis->dma)
		return -ENOMEM;

	csis->pmu = syscon_regmap_lookup_by_phandle(dev->of_node,
						    "samsung,pmu-syscon");
	if (IS_ERR(csis->pmu))
		return dev_err_probe(dev, PTR_ERR(csis->pmu),
				     "failed to get PMU syscon\n");

	csis->isppre = syscon_regmap_lookup_by_phandle(dev->of_node,
						       "samsung,isppre-sysreg");
	if (IS_ERR(csis->isppre))
		return dev_err_probe(dev, PTR_ERR(csis->isppre),
				     "failed to get ISPPRE sysreg\n");

	if (of_property_read_u32(dev->of_node, "samsung,pmu-iso-offset",
				 &csis->pmu_iso_offset))
		csis->pmu_iso_offset = CSIS_PMU_ISO_OFFSET;
	if (of_property_read_u32(dev->of_node, "samsung,phy-reset-bit",
				 &csis->phy_reset_bit))
		csis->phy_reset_bit = 0;
	if (of_property_read_u32(dev->of_node, "samsung,csi-ch",
				 &csis->csi_ch))
		csis->csi_ch = 2;
	csis->cfg_width = CSIS_DEFAULT_WIDTH;
	csis->cfg_height = CSIS_DEFAULT_HEIGHT;
	csis->cfg_vc1_height = 684;
	csis->cfg_speed = CSIS_DEFAULT_SPEED;

	/*
	 * Keep CMU_TOP's ISPPRE bus clock in HW-auto-gate mode across
	 * pd_isppre power cycles so the PMU Q-Channel power-down handshake
	 * never stalls with ISPPRE_STATES=0x15.
	 */
	csis->bus_clk = devm_clk_get_optional_enabled(dev, "bus");
	if (IS_ERR(csis->bus_clk))
		return dev_err_probe(dev, PTR_ERR(csis->bus_clk),
				     "failed to get bus clock\n");

	csis->cis_clk = devm_clk_get_optional(dev, "cis");
	if (IS_ERR(csis->cis_clk))
		return dev_err_probe(dev, PTR_ERR(csis->cis_clk),
				     "failed to get cis clock\n");

	platform_set_drvdata(pdev, csis);

	pm_runtime_set_suspended(dev);
	pm_runtime_set_autosuspend_delay(dev, 100);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	ret = pm_runtime_resume_and_get(dev);
	if (ret) {
		dev_err_probe(dev, ret, "failed to power the ISPPRE domain\n");
		goto err_pm;
	}

	csis->version = csis_read(csis, CSIS_REG_VERSION);
	dev_info(dev, "CSIS version 0x%08x (v%u.%u.%u)\n", csis->version,
		 (csis->version >> 24) & 0xff,
		 (csis->version >> 16) & 0xff,
		 (csis->version >> 8) & 0xff);

	irq = platform_get_irq_byname_optional(pdev, "csi");
	if (irq > 0) {
		ret = devm_request_irq(dev, irq, exynos_csis_irq, 0,
				       dev_name(dev), csis);
		if (ret)
			dev_warn(dev, "failed to request CSIS irq: %d\n", ret);
	}

	v4l2_subdev_init(&csis->sd, &exynos_csis_subdev_ops);
	csis->sd.dev = dev;
	csis->sd.fwnode = dev_fwnode(dev);
	csis->sd.owner = THIS_MODULE;
	csis->sd.state_lock = &csis->lock;
	csis->sd.internal_ops = &exynos_csis_internal_ops;
	csis->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	csis->sd.entity.function = MEDIA_ENT_F_VID_IF_BRIDGE;
	csis->sd.entity.ops = &exynos_csis_entity_ops;
	snprintf(csis->sd.name, sizeof(csis->sd.name), "exynos-csis%u", csis->csi_ch);

	csis->pads[0].flags = MEDIA_PAD_FL_SINK;
	csis->pads[1].flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&csis->sd.entity, 2, csis->pads);
	if (ret)
		goto err_power;

	ret = v4l2_subdev_init_finalize(&csis->sd);
	if (ret)
		goto err_media;

	ret = v4l2_async_register_subdev(&csis->sd);
	if (ret)
		goto err_subdev;

	if (csis->csi_ch < EXYNOS_CSIS_MAX_CH)
		exynos_csis_instances[csis->csi_ch] = csis;
	if (!exynos_csis_active)
		exynos_csis_active = csis;

	ret = sysfs_create_group(&dev->kobj, &exynos_csis_attr_group);
	if (ret)
		goto err_unregister;

	/* Release probe ref so ISPPRE and CSIS clocks power off when idle. */
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
	return 0;

err_unregister:
	v4l2_async_unregister_subdev(&csis->sd);
err_subdev:
	v4l2_subdev_cleanup(&csis->sd);
err_media:
	media_entity_cleanup(&csis->sd.entity);
err_power:
	pm_runtime_put_sync(dev);
err_pm:
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_disable(dev);
	return ret;
}

static void exynos_csis_remove(struct platform_device *pdev)
{
	struct exynos_csis *csis = platform_get_drvdata(pdev);

	if (csis->csi_ch < EXYNOS_CSIS_MAX_CH &&
	    exynos_csis_instances[csis->csi_ch] == csis)
		exynos_csis_instances[csis->csi_ch] = NULL;
	if (exynos_csis_active == csis)
		exynos_csis_active = NULL;
	sysfs_remove_group(&pdev->dev.kobj, &exynos_csis_attr_group);
	exynos_csis_stop(csis);
	if (csis->buf)
		dma_free_attrs(csis->dev, csis->buf_size, csis->buf,
			       csis->buf_phys, DMA_ATTR_FORCE_CONTIGUOUS);
	v4l2_async_unregister_subdev(&csis->sd);
	v4l2_subdev_cleanup(&csis->sd);
	media_entity_cleanup(&csis->sd.entity);
	pm_runtime_dont_use_autosuspend(csis->dev);
	pm_runtime_disable(csis->dev);
	mutex_destroy(&csis->lock);
}

struct v4l2_subdev *exynos_csis_get_subdev_ch(u32 ch)
{
	if (ch < EXYNOS_CSIS_MAX_CH && exynos_csis_instances[ch])
		return &exynos_csis_instances[ch]->sd;
	return NULL;
}
EXPORT_SYMBOL_GPL(exynos_csis_get_subdev_ch);

struct v4l2_subdev *exynos_csis_get_subdev(void)
{
	return exynos_csis_active ? &exynos_csis_active->sd : NULL;
}
EXPORT_SYMBOL_GPL(exynos_csis_get_subdev);

void exynos_csis_set_cfg_ch(u32 ch, u32 width, u32 height, u32 vc1_height,
			    u32 speed)
{
	struct exynos_csis *csis;

	if (ch >= EXYNOS_CSIS_MAX_CH || !exynos_csis_instances[ch])
		return;
	csis = exynos_csis_instances[ch];
	csis->cfg_width = width;
	csis->cfg_height = height;
	csis->cfg_vc1_height = vc1_height;
	csis->cfg_speed = speed;
}
EXPORT_SYMBOL_GPL(exynos_csis_set_cfg_ch);

void exynos_csis_set_vsync_cb_ch(u32 ch, void (*cb)(void *ctx, u32 fcount),
				 void *ctx)
{
	struct exynos_csis *csis;
	unsigned long flags;

	if (ch >= EXYNOS_CSIS_MAX_CH || !exynos_csis_instances[ch])
		return;
	csis = exynos_csis_instances[ch];
	if (cb)
		exynos_csis_active = csis;
	spin_lock_irqsave(&csis->cb_lock, flags);
	csis->vsync_cb = cb;
	csis->vsync_ctx = ctx;
	spin_unlock_irqrestore(&csis->cb_lock, flags);
}
EXPORT_SYMBOL_GPL(exynos_csis_set_vsync_cb_ch);

void exynos_csis_set_vsync_cb(void (*cb)(void *ctx, u32 fcount), void *ctx)
{
	struct exynos_csis *csis = exynos_csis_active;
	unsigned long flags;

	if (!csis)
		return;
	spin_lock_irqsave(&csis->cb_lock, flags);
	csis->vsync_cb = cb;
	csis->vsync_ctx = ctx;
	spin_unlock_irqrestore(&csis->cb_lock, flags);
}
EXPORT_SYMBOL_GPL(exynos_csis_set_vsync_cb);

u32 exynos_csis_get_fcount(void)
{
	struct exynos_csis *csis = exynos_csis_active;

	return csis ? (u32)atomic_read(&csis->fcount) : 0;
}
EXPORT_SYMBOL_GPL(exynos_csis_get_fcount);

static const struct of_device_id exynos_csis_of_match[] = {
	{ .compatible = "samsung,exynos9820-csis" },
	{ }
};
MODULE_DEVICE_TABLE(of, exynos_csis_of_match);

static struct platform_driver exynos_csis_driver = {
	.probe = exynos_csis_probe,
	.remove = exynos_csis_remove,
	.driver = {
		.name = "exynos-csis",
		.of_match_table = exynos_csis_of_match,
		.pm = pm_ptr(&exynos_csis_pm_ops),
	},
};
module_platform_driver(exynos_csis_driver);

MODULE_DESCRIPTION("Samsung Exynos9820 CSIS capture bring-up");
MODULE_AUTHOR("gki_world");
MODULE_LICENSE("GPL");
