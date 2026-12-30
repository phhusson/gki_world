// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Exynos9820 DisplayPort (0x130b0000) AUX/DPCD/EDID bring-up driver.
 * Register offsets match Samsung dpu20/cal_9820/regs-displayport.h.
 */

#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>

#include <drm/display/drm_dp_helper.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/clients/drm_client_setup.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_encoder.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>

#define DP_SYSTEM_MAIN_LINK_LANE_COUNT		0x0010
#define DP_SYSTEM_SW_FUNCTION_ENABLE		0x0014
#define DP_SW_FUNC_EN				BIT(0)

#define DP_SYSTEM_COMMON_FUNCTION_ENABLE	0x0018
#define DP_PCS_FUNC_EN				BIT(1)
#define DP_AUX_FUNC_EN				BIT(0)

#define DP_SYSTEM_SST1_FUNCTION_ENABLE		0x001c
#define DP_SST1_AUDIO_FIFO_FUNC_EN		BIT(2)
#define DP_SST1_AUDIO_FUNC_EN			BIT(1)
#define DP_SST1_VIDEO_FUNC_EN			BIT(0)

#define DP_SST1_MAIN_CONTROL			0x5000
#define DP_SST1_MAUD_MODE			BIT(10)
#define DP_SST1_MAIN_FIFO_CONTROL		0x5004
#define DP_SST1_CLEAR_AUDIO_FIFO		BIT(3)
#define DP_SST1_MAUD_MASTER_MODE		0x505c
#define DP_SST1_NAUD_MASTER_MODE		0x5060
#define DP_SST1_MAUD_SFR_CONFIGURE		0x5064
#define DP_SST1_NAUD_SFR_CONFIGURE		0x5068

#define DP_SST1_AUDIO_CONTROL			0x5800
#define DP_SST1_AUDIO_ENABLE			0x5804
#define DP_SST1_AUDIO_MASTER_TIMING_GEN		0x5808
#define DP_SST1_AUDIO_DMA_REQ_CFG		0x580c
#define DP_SST1_AUDIO_DATA_WRITE_FIFO		0x5818
#define DP_SST1_AUDIO_BIST_CONTROL		0x5830
#define DP_SST1_AUDIO_BIST_CH_STATUS0		0x5834
#define DP_SST1_AUDIO_BIST_CH_STATUS1		0x5838
#define DP_SST1_AUDIO_BUFFER_CONTROL		0x583c
#define DP_SST1_AUDIO_CH_1_4_REMAP		0x5840
#define DP_SST1_AUDIO_CH_5_8_REMAP		0x5844
#define DP_SST1_AUDIO_CH_1_2_STATUS0		0x5860
#define DP_SST1_AUDIO_CH_1_2_STATUS1		0x5864

#define DP_SST1_INFOFRAME_UPDATE		0x5c04
#define DP_SST1_INFOFRAME_SEND			0x5c08
#define DP_SST1_AUDIO_INFO_BIT			BIT(3)
#define DP_SST1_INFOFRAME_AUDIO_DATA0		0x5c50
#define DP_SST1_INFOFRAME_AUDIO_DATA1		0x5c54
#define DP_SST1_INFOFRAME_AUDIO_DATA2		0x5c58

#define DP_SYSTEM_PLL_LOCK_CONTROL		0x002c
#define DP_PLL_LOCK_STATUS			BIT(4)

#define DP_SYSTEM_IRQ_COMMON_STATUS		0x0108

#define DP_PCS_CONTROL				0x3000
#define DP_PCS_LINK_TRAINING_SHIFT		4
#define DP_PCS_SCRAMBLE_BYPASS			BIT(0)

#define DP_PCS_LANE_CONTROL			0x3004

#define DP_AUX_CONTROL				0x1000
#define DP_AUX_REPLY_TIMER_MODE_MASK		GENMASK(13, 12)
#define DP_AUX_TIMEOUT_1800US			(0x3 << 12)
#define DP_AUX_PN_INV				BIT(1)

#define DP_AUX_TRANSACTION_START		0x1004
#define DP_AUX_TRAN_START			BIT(0)

#define DP_AUX_BUFFER_CLEAR			0x1008
#define DP_AUX_BUF_CLR				BIT(0)

#define DP_AUX_ADDR_ONLY_COMMAND		0x100c
#define DP_ADDR_ONLY_CMD			BIT(0)

#define DP_AUX_REQUEST_CONTROL			0x1010
#define DP_REQ_COMM_SHIFT			28
#define DP_REQ_ADDR_SHIFT			8

#define DP_AUX_COMMAND_CONTROL			0x1014
#define DP_DEFER_CTRL_EN			BIT(8)

#define DP_AUX_MONITOR_1			0x1018
#define DP_AUX_CMD_STATUS_MASK			GENMASK(11, 8)
#define DP_AUX_MONITOR_2			0x101c

#define DP_AUX_TX_DATA_SET0			0x1030
#define DP_AUX_RX_DATA_SET0			0x1040

#define DP_AUX_CMD_I2C_WRITE			0x4
#define DP_AUX_CMD_I2C_READ			0x5
#define DP_AUX_CMD_DPCD_WRITE			0x8
#define DP_AUX_CMD_DPCD_READ			0x9

#define DP_EDID_I2C_ADDR			0x50

/* EVT1 combo PHY default SFR table from vendor dpu20/cal_9820/displayport_reg.c */
static const u32 dp_phy_evt1_defaults[][2] = {
	{0x0830, 0x07}, {0x085c, 0x80}, {0x1030, 0x07}, {0x105c, 0x80},
	{0x1830, 0x07}, {0x185c, 0x80}, {0x2030, 0x07}, {0x205c, 0x80},
	{0x0228, 0x38}, {0x0104, 0x44}, {0x0248, 0x44}, {0x038c, 0x02},
	{0x0878, 0x04}, {0x1878, 0x04}, {0x09a4, 0x07}, {0x09a8, 0x22},
	{0x19a4, 0x07}, {0x19a8, 0x22}, {0x0994, 0x12}, {0x1994, 0x12},
	{0x0998, 0x12}, {0x1998, 0x12}, {0x099c, 0x48}, {0x199c, 0x48},
	{0x0898, 0x77}, {0x1898, 0x77}, {0x0054, 0x01}, {0x00e0, 0x38},
	{0x0060, 0x24}, {0x0064, 0x77}, {0x0070, 0x76}, {0x0234, 0xe8},
};

/* EVT1 {amp, post, pre, idrv, accdrv} */
static const u32 dp_phy_tune[4][4][5] = {
	{ {0x21, 0x10, 0x42, 0xe5, 0x60}, {0x25, 0x14, 0x42, 0xe5, 0x60},
	  {0x26, 0x17, 0x43, 0xe5, 0x60}, {0x2b, 0x1c, 0x43, 0xe7, 0x60} },
	{ {0x26, 0x10, 0x42, 0xe7, 0x60}, {0x2b, 0x15, 0x42, 0xe7, 0x60},
	  {0x2b, 0x18, 0x43, 0xe7, 0x60}, {0x2b, 0x18, 0x43, 0xe7, 0x60} },
	{ {0x2a, 0x10, 0x42, 0xe7, 0x60}, {0x2b, 0x15, 0x43, 0xe7, 0x60},
	  {0x2b, 0x15, 0x43, 0xe7, 0x60}, {0x2b, 0x15, 0x43, 0xe7, 0x60} },
	{ {0x2b, 0x10, 0x43, 0xe7, 0x60}, {0x2b, 0x10, 0x43, 0xe7, 0x60},
	  {0x2b, 0x10, 0x43, 0xe7, 0x60}, {0x2b, 0x10, 0x43, 0xe7, 0x60} },
};

static const u32 dp_trsv_base[4] = { 0x0810, 0x1010, 0x1810, 0x2010 };
static const u32 dp_txclk_inv_reg[4] = { 0x0854, 0x1054, 0x1854, 0x2054 };

struct exynos9820_dp_aux {
	struct device *dev;
	void __iomem *link;
	void __iomem *phy;
	struct gpio_desc *aux_sw_oe;
	struct gpio_desc *sbu_sw_sel;
	u8 dpcd[16];
	u8 edid[128];
	bool dpcd_valid;
	bool edid_valid;
	unsigned int lanes;
	unsigned int bw_code;
	unsigned int sbu_sel;
	struct device *fb_dev;
	void *fb_vaddr;
	dma_addr_t fb_dma;
	size_t fb_size;

	struct drm_device drm;
	struct drm_dp_aux dp_aux;
	struct drm_plane primary;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct mutex lock;
	struct mutex aux_lock;
	bool hpd_connected;
	bool drm_active;
	void __iomem *decon0;
	void __iomem *decon2;
	void __iomem *dma_base;
	void __iomem *dpp_gf1;

	/* DP SST1 ALSA audio state (fed via SST1_AUDIO_DATA_WRITE_FIFO 0x5818) */
	struct snd_card *snd_card;
	struct snd_pcm *snd_pcm;
	struct snd_pcm_substream *aud_substream;
	struct hrtimer aud_timer;
	spinlock_t aud_lock;
	ktime_t aud_tick_ns;
	u32 aud_buf_bytes;
	u32 aud_period_bytes;
	u32 aud_pos;
	u32 aud_period_acc;
	u64 aud_words_written;
	u32 aud_underruns;
	u32 aud_rate;
	u32 aud_channels;
	u32 aud_bit_code;
	u32 aud_packed_mode;
	u32 aud_burst_len;
	bool aud_running;
	bool aud_bist_on;
};

static int dp_aux_xfer(struct exynos9820_dp_aux *dp, u8 cmd, u32 addr,
		       u32 len, const u8 *tx, u8 *rx, bool addr_only)
{
	u32 val, mon1, mon2;
	int i, cnt, retry;

	mutex_lock(&dp->aux_lock);
	for (retry = 0; retry < 3; retry++) {
		writel(DP_AUX_BUF_CLR, dp->link + DP_AUX_BUFFER_CLEAR);
		writel(DP_DEFER_CTRL_EN, dp->link + DP_AUX_COMMAND_CONTROL);
		writel(addr_only ? DP_ADDR_ONLY_CMD : 0,
		       dp->link + DP_AUX_ADDR_ONLY_COMMAND);

		if (tx && len) {
			for (i = 0; i < len; i++) {
				u32 off = DP_AUX_TX_DATA_SET0 + ((i / 4) * 4);
				u32 shift = (i % 4) * 8;

				val = readl(dp->link + off);
				val &= ~(0xffu << shift);
				val |= (u32)tx[i] << shift;
				writel(val, dp->link + off);
			}
		}

		val = ((u32)cmd << DP_REQ_COMM_SHIFT) |
		      ((addr & 0xfffff) << DP_REQ_ADDR_SHIFT) |
		      ((len ? (len - 1) : 0) & 0x3f);
		writel(val, dp->link + DP_AUX_REQUEST_CONTROL);

		writel(DP_AUX_TRAN_START, dp->link + DP_AUX_TRANSACTION_START);
		for (cnt = 5000; cnt > 0; cnt--) {
			if (!(readl(dp->link + DP_AUX_TRANSACTION_START) & DP_AUX_TRAN_START))
				break;
			udelay(10);
		}
		if (!cnt) {
			dev_warn(dp->dev, "AUX timeout (cmd=0x%x addr=0x%x)\n", cmd, addr);
			mutex_unlock(&dp->aux_lock);
			return -ETIMEDOUT;
		}

		mon1 = readl(dp->link + DP_AUX_MONITOR_1);
		mon2 = readl(dp->link + DP_AUX_MONITOR_2);
		if ((mon1 & DP_AUX_CMD_STATUS_MASK) || mon2) {
			dev_dbg(dp->dev, "AUX err cmd=0x%x addr=0x%x mon1=0x%08x mon2=0x%08x (try %d)\n",
				cmd, addr, mon1, mon2, retry);
			udelay(400);
			continue;
		}

		if (rx && len) {
			for (i = 0; i < len; i++) {
				u32 off = DP_AUX_RX_DATA_SET0 + ((i / 4) * 4);
				u32 shift = (i % 4) * 8;

				rx[i] = (readl(dp->link + off) >> shift) & 0xff;
			}
		}

		mutex_unlock(&dp->aux_lock);
		return 0;
	}

	mutex_unlock(&dp->aux_lock);
	return -EIO;
}

static int dp_edid_read_block0(struct exynos9820_dp_aux *dp, u8 *out)
{
	u8 offset = 0;
	int i, ret;

	ret = dp_aux_xfer(dp, DP_AUX_CMD_I2C_WRITE, DP_EDID_I2C_ADDR,
			  0, NULL, NULL, true);
	if (ret)
		return ret;

	ret = dp_aux_xfer(dp, DP_AUX_CMD_I2C_WRITE, DP_EDID_I2C_ADDR,
			  1, &offset, NULL, false);
	if (ret)
		return ret;

	for (i = 0; i < 128; i += 16) {
		ret = dp_aux_xfer(dp, DP_AUX_CMD_I2C_READ, DP_EDID_I2C_ADDR,
				  16, NULL, out + i, false);
		if (ret)
			return ret;
	}

	dp_aux_xfer(dp, DP_AUX_CMD_I2C_READ, DP_EDID_I2C_ADDR,
		    0, NULL, NULL, true);
	return 0;
}

static ssize_t regs_show(struct device *dev,
			 struct device_attribute *attr, char *buf)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);

	return sysfs_emit(buf,
		"sw_func=0x%08x cmn_func=0x%08x sst1_func=0x%08x irq_cmn=0x%08x\n"
		"aux_ctrl=0x%08x aux_mon1=0x%08x aux_mon2=0x%08x\n"
		"pma_0288=0x%08x pma_0350=0x%08x\n"
		"dpcd_valid=%d dpcd=%*ph\n"
		"edid_valid=%d\n",
		readl(dp->link + DP_SYSTEM_SW_FUNCTION_ENABLE),
		readl(dp->link + DP_SYSTEM_COMMON_FUNCTION_ENABLE),
		readl(dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE),
		readl(dp->link + DP_SYSTEM_IRQ_COMMON_STATUS),
		readl(dp->link + DP_AUX_CONTROL),
		readl(dp->link + DP_AUX_MONITOR_1),
		readl(dp->link + DP_AUX_MONITOR_2),
		dp->phy ? readl(dp->phy + 0x0288) : 0,
		dp->phy ? readl(dp->phy + 0x0350) : 0,
		dp->dpcd_valid, 16, dp->dpcd,
		dp->edid_valid);
}
static DEVICE_ATTR_RO(regs);

static ssize_t edid_show(struct device *dev,
			 struct device_attribute *attr, char *buf)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);

	if (!dp->edid_valid)
		return sysfs_emit(buf, "none\n");

	return sysfs_emit(buf, "%*phN%*phN\n", 64, dp->edid, 64, dp->edid + 64);
}
static DEVICE_ATTR_RO(edid);

static void dp_set_phy_tune_pin_c(struct exynos9820_dp_aux *dp,
				  bool dp_sw_sel, unsigned int lanes,
				  const u8 *sw, const u8 *pe)
{
	/* Vendor PIN_C/D lane mapping: dp_sw_sel = !gpio_sw_sel (!sbu_sel) */
	static const u8 map_norm[4] = { 0, 1, 3, 2 };
	static const u8 map_rev[4]  = { 3, 2, 0, 1 };
	const u8 *m = dp_sw_sel ? map_rev : map_norm;
	int i, j;

	for (i = 0; i < lanes; i++) {
		u32 base = dp_trsv_base[m[i]];
		u8 s = sw[i] & 3, p = pe[i] & 3;

		for (j = 0; j < 5; j++)
			writel(dp_phy_tune[s][p][j], dp->phy + base + j * 4);
	}
}

static void dp_set_training_pattern(struct exynos9820_dp_aux *dp, u8 pat)
{
	u32 val;

	/* Clear PCS_TEST_PATTERN_CONTROL LINK_QUALITY_PATTERN_SET */
	val = readl(dp->link + 0x3008);
	val &= ~0x7u;
	writel(val, dp->link + 0x3008);

	val = readl(dp->link + DP_PCS_CONTROL);
	val &= ~((0x3u << DP_PCS_LINK_TRAINING_SHIFT) | DP_PCS_SCRAMBLE_BYPASS);
	val |= (u32)pat << DP_PCS_LINK_TRAINING_SHIFT;
	if (pat)
		val |= DP_PCS_SCRAMBLE_BYPASS;
	writel(val, dp->link + DP_PCS_CONTROL);
}

static int dp_train_link(struct exynos9820_dp_aux *dp, unsigned int sbu_sel,
			 unsigned int lanes, unsigned int bw_code)
{
	struct device *dev = dp->dev;
	u8 sw[4] = {}, pe[4] = {}, lset[4], st[6] = {};
	u8 cfg[2], pat;
	u32 val, lane_map;
	bool dp_sw_sel = !sbu_sel;
	int i, t, ret;

	if (!dp->phy)
		return -ENODEV;
	if (lanes != 1 && lanes != 2 && lanes != 4)
		return -EINVAL;

	dp->sbu_sel = !!sbu_sel;
	if (dp->sbu_sw_sel)
		gpiod_set_value(dp->sbu_sw_sel, !!sbu_sel);
	if (dp->aux_sw_oe) {
		gpiod_set_value(dp->aux_sw_oe, 0);
		msleep(50);
	}

	/* 1. Reset and initialize DP combo PHY (EVT1, Pin C / Pin D) */
	val = readl(dp->phy + 0x038c);
	val &= ~BIT(2); /* DP_CMN_RSTN = 0 */
	writel(val, dp->phy + 0x038c);

	for (i = 0; i < ARRAY_SIZE(dp_phy_evt1_defaults); i++)
		writel(dp_phy_evt1_defaults[i][1],
		       dp->phy + dp_phy_evt1_defaults[i][0]);

	/* CMN_REG0009 (0x0024): ANA_AUX_TX_LVL_CTRL is bits [6:3] */
	val = readl(dp->phy + 0x0024);
	val = (val & ~(0x0fu << 3)) | (0x0du << 3);
	writel(val, dp->phy + 0x0024);

	/* Link bandwidth BEFORE lane mode (matches vendor displayport_drv.c:387-413) */
	val = readl(dp->phy + 0x028c);
	val &= ~(0x3u << 5);
	val |= (bw_code == 0x14 ? 2u : bw_code == 0x0a ? 1u : 0u) << 5;
	writel(val, dp->phy + 0x028c);

	/* Lane mux & enable: Pin C (4-lane=0xff) or Pin D (2-lane+USB3: 0xcc / 0x33) */
	if (lanes == 2) {
		u32 lane_mask = dp_sw_sel ? 0x0cu : 0x03u;

		for (i = 0; i < 4; i++) {
			val = readl(dp->phy + dp_txclk_inv_reg[i]);
			if ((lane_mask & BIT(i)) && bw_code < 0x14)
				val |= BIT(1);
			else
				val &= ~BIT(1);
			writel(val, dp->phy + dp_txclk_inv_reg[i]);
		}
		writel(dp_sw_sel ? 0xcc : 0x33, dp->phy + 0x0288);
	} else {
		for (i = 0; i < 4; i++) {
			val = readl(dp->phy + dp_txclk_inv_reg[i]);
			if (bw_code < 0x14)
				val |= BIT(1);
			else
				val &= ~BIT(1);
			writel(val, dp->phy + dp_txclk_inv_reg[i]);
		}
		writel(0xff, dp->phy + 0x0288);
	}

	/* Disable ROPLL SSC */
	val = readl(dp->phy + 0x02d0);
	val &= ~BIT(1);
	writel(val, dp->phy + 0x02d0);

	/* Set lane count & enhanced framing BEFORE releasing PHY reset */
	writel(lanes, dp->link + DP_SYSTEM_MAIN_LINK_LANE_COUNT);
	val = readl(dp->link + 0x5000); /* SST1_MAIN_CONTROL */
	val |= BIT(5);                  /* ENHANCED_MODE */
	writel(val, dp->link + 0x5000);

	/* Vendor reset hold before releasing DP_INIT_RSTN / DP_CMN_RSTN */
	udelay(60);

	/* Release PHY reset */
	writel(BIT(3) | BIT(1), dp->phy + 0x038c);
	udelay(1);
	writel(BIT(3) | BIT(2) | BIT(1), dp->phy + 0x038c);

	for (i = 0; i < 300; i++) {
		if (readl(dp->link + DP_SYSTEM_PLL_LOCK_CONTROL) & DP_PLL_LOCK_STATUS)
			break;
		udelay(1);
	}
	dev_info(dev, "DP PHY PLL lock: %s (%dus) ctrl=0x%08x\n",
		 i < 300 ? "LOCKED" : "TIMEOUT", i,
		 readl(dp->link + DP_SYSTEM_PLL_LOCK_CONTROL));

	/* 2. Enable link controller & lane map */
	val = readl(dp->link + DP_SYSTEM_COMMON_FUNCTION_ENABLE);
	val |= DP_PCS_FUNC_EN | DP_AUX_FUNC_EN;
	writel(val, dp->link + DP_SYSTEM_COMMON_FUNCTION_ENABLE);
	writel(DP_SST1_VIDEO_FUNC_EN, dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);
	writel(DP_SW_FUNC_EN, dp->link + DP_SYSTEM_SW_FUNCTION_ENABLE);
	writel(lanes, dp->link + DP_SYSTEM_MAIN_LINK_LANE_COUNT);

	/* Match DPCD 0x101 enhanced framing bit (BIT(7)) */
	val = readl(dp->link + 0x5000); /* SST1_MAIN_CONTROL */
	val |= BIT(5);                  /* ENHANCED_MODE */
	writel(val, dp->link + 0x5000);

	/* Pin C/D lane map: dp_sw_sel = !sbu_sel; rev=(3,2,0,1)=0x1023, norm=(0,1,3,2)=0x2310 */
	lane_map = dp_sw_sel ? ((1 << 12) | (0 << 8) | (2 << 4) | 3) :
			       ((2 << 12) | (3 << 8) | (1 << 4) | 0);
	val = readl(dp->link + DP_PCS_LANE_CONTROL);
	val = (val & ~0x1fffffu) | lane_map;
	writel(val, dp->link + DP_PCS_LANE_CONTROL);

	/* Set AUX timeout 1800us; external SBU switch already handles P/N swap */
	val = readl(dp->link + DP_AUX_CONTROL);
	val = (val & ~(DP_AUX_REPLY_TIMER_MODE_MASK | DP_AUX_PN_INV)) |
	      DP_AUX_TIMEOUT_1800US;
	writel(val, dp->link + DP_AUX_CONTROL);

	/* 3. Wake sink to D0, read DPCD training capabilities, configure link */
	{
		u8 pwr_d0 = 0x01, pwr_rb = 0;
		u8 caps[16] = {}, sink_st[2] = {}, sink_id[12] = {}, branch_id[12] = {};
		u8 ds_cap[4] = {}, err_cnt[4] = {};
		u8 coding[2] = { 0x00, 0x01 }; /* 0x107: no SSC, 0x108: ANSI 8B/10B */
		u32 cr_us = 200;
		u32 eq_us = 4000;
		bool tps3_cap = false;
		bool cr_ok = false;
		bool eq_ok = false;

		dev_info(dev, "DP train start: sbu_sel=%u dp_sw_sel=%u lanes=%u bw=0x%02x pma_0288=0x%02x pma_028c=0x%02x pma_0350=0x%02x pma_0354=0x%02x pma_038c=0x%02x pcs=0x%08x/0x%08x/0x%08x\n",
			 sbu_sel, dp_sw_sel, lanes, bw_code,
			 readl(dp->phy + 0x0288), readl(dp->phy + 0x028c),
			 readl(dp->phy + 0x0350), readl(dp->phy + 0x0354),
			 readl(dp->phy + 0x038c),
			 readl(dp->link + DP_PCS_CONTROL),
			 readl(dp->link + DP_PCS_LANE_CONTROL),
			 readl(dp->link + 0x3018));

		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00600, 1,
			    &pwr_d0, NULL, false);
		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00600, 1,
			    NULL, &pwr_rb, false);
		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00200, 2,
			    NULL, sink_st, false);
		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00400, 12,
			    NULL, sink_id, false);
		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00500, 12,
			    NULL, branch_id, false);
		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00080, 4,
			    NULL, ds_cap, false);
		dev_info(dev, "DP sink: pwr=0x%02x cnt=0x%02x irq=0x%02x ds=%*ph sink=%*ph branch=%*ph\n",
			 pwr_rb, sink_st[0], sink_st[1], 4, ds_cap, 12, sink_id, 12, branch_id);

		if (!dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00000, 16,
				 NULL, caps, false)) {
			u8 rd_int = min_t(u8, caps[0x0e] & 0x7f, 4);

			tps3_cap = !!(caps[2] & BIT(6));
			cr_us = rd_int ? (u32)rd_int * 4000U : 200U;
			eq_us = rd_int ? (u32)rd_int * 4000U : 400U;
			dev_info(dev, "DP train caps: rev=0x%02x max_bw=0x%02x max_ln=%u tps3=%d rd_int=0x%02x (cr=%uus eq=%uus)\n",
				 caps[0], caps[1], caps[2] & 0x1f, tps3_cap,
				 rd_int, cr_us, eq_us);
		}

		cfg[0] = bw_code;
		cfg[1] = 0x80 | lanes; /* Enhanced framing + lane count */
		ret = dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00100, 2,
				  cfg, NULL, false);
		if (ret) {
			dev_warn(dev, "DPCD 0x100 write failed: %d\n", ret);
			return ret;
		}
		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00107, 2,
			    coding, NULL, false);

		dp->lanes = lanes;
		dp->bw_code = bw_code;

		/* 4. Clock Recovery (TPS1) — respect DPCD[0x0e] TRAINING_AUX_RD_INTERVAL */
		dp_set_phy_tune_pin_c(dp, dp_sw_sel, lanes, sw, pe);
		dp_set_training_pattern(dp, 1);
		pat = 0x21; /* TPS1, scrambling disabled */
		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00102, 1,
			    &pat, NULL, false);

		for (t = 0; t < 16; t++) {
			dp_set_phy_tune_pin_c(dp, dp_sw_sel, lanes, sw, pe);
			for (i = 0; i < 4; i++) {
				u8 max_pe = 3 - (sw[i] & 3);
				u8 p_eff = min_t(u8, pe[i] & 3, max_pe);

				lset[i] = (sw[i] & 3) | (p_eff << 3) |
					  ((sw[i] & 3) == 3 ? BIT(2) : 0) |
					  (pe[i] >= max_pe ? BIT(5) : 0);
			}
			dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00103, 4,
				    lset, NULL, false);
			usleep_range(cr_us, cr_us + 200);
			ret = dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00202, 6,
					  NULL, st, false);
			if (ret) {
				dev_warn(dev, "CR DPCD 0x202 read failed: %d\n", ret);
				break;
			}
			dev_info(dev, "CR try %d: st=%*ph sw=%u,%u,%u,%u pe=%u,%u,%u,%u\n",
				 t, 6, st, sw[0], sw[1], sw[2], sw[3],
				 pe[0], pe[1], pe[2], pe[3]);
			if ((lanes == 4 && (st[0] & 0x11) == 0x11 && (st[1] & 0x11) == 0x11) ||
			    (lanes == 2 && (st[0] & 0x11) == 0x11) ||
			    (lanes == 1 && (st[0] & 0x01) == 0x01)) {
				dev_info(dev, "DP Clock Recovery LOCKED!\n");
				cr_ok = true;
				break;
			}
			for (i = 0; i < lanes; i++) {
				u8 adj = (st[4 + (i / 2)] >> ((i & 1) * 4)) & 0xf;

				sw[i] = adj & 3;
				pe[i] = min_t(u8, (adj >> 2) & 3, 3 - sw[i]);
			}
		}

		if (cr_ok) {
			/* 5. Channel Equalization (TPS3 if supported, else TPS2) */
			u8 eq_tps = tps3_cap ? 3 : 2;

			dp_set_training_pattern(dp, eq_tps);
			pat = 0x20 | eq_tps;
			dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00102, 1,
				    &pat, NULL, false);
			dev_info(dev, "EQ using TPS%u (wait=%uus)\n", eq_tps, eq_us);

			for (t = 0; t < 8; t++) {
				bool lane_cr_ok;

				dp_set_phy_tune_pin_c(dp, dp_sw_sel, lanes, sw, pe);
				for (i = 0; i < 4; i++) {
					u8 max_pe = 3 - (sw[i] & 3);
					u8 p_eff = min_t(u8, pe[i] & 3, max_pe);

					lset[i] = (sw[i] & 3) | (p_eff << 3) |
						  ((sw[i] & 3) == 3 ? BIT(2) : 0) |
						  (pe[i] >= max_pe ? BIT(5) : 0);
				}
				dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00103, 4,
					    lset, NULL, false);
				usleep_range(eq_us, eq_us + 200);
				ret = dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00202, 6,
						  NULL, st, false);
				if (ret) {
					dev_warn(dev, "EQ DPCD 0x202 read failed: %d\n", ret);
					break;
				}
				dev_info(dev, "EQ try %d: st=%*ph sw=%u,%u,%u,%u pe=%u,%u,%u,%u\n",
					 t, 6, st, sw[0], sw[1], sw[2], sw[3],
					 pe[0], pe[1], pe[2], pe[3]);
				lane_cr_ok = (lanes == 4 && (st[0] & 0x11) == 0x11 && (st[1] & 0x11) == 0x11) ||
					     (lanes == 2 && (st[0] & 0x11) == 0x11) ||
					     (lanes == 1 && (st[0] & 0x01) == 0x01);
				if (!lane_cr_ok) {
					dev_warn(dev, "EQ lost CR lock, aborting\n");
					break;
				}
				if ((st[2] & 0x01) &&
				    ((lanes == 4 && st[0] == 0x77 && st[1] == 0x77) ||
				     (lanes == 2 && st[0] == 0x77) ||
				     (lanes == 1 && (st[0] & 0x07) == 0x07))) {
					dev_info(dev, "DP LINK TRAINING PASSED (%u lanes, bw=0x%02x)!\n",
						 lanes, bw_code);
					eq_ok = true;
					break;
				}
				for (i = 0; i < lanes; i++) {
					u8 adj = (st[4 + (i / 2)] >> ((i & 1) * 4)) & 0xf;

					sw[i] = adj & 3;
					pe[i] = min_t(u8, (adj >> 2) & 3, 3 - sw[i]);
				}
			}
			if (!dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00210, 4,
					 NULL, err_cnt, false))
				dev_info(dev, "DP sym_err_cnt: ln0=0x%04x ln1=0x%04x\n",
					 err_cnt[0] | (err_cnt[1] << 8),
					 err_cnt[2] | (err_cnt[3] << 8));
		} else {
			dev_warn(dev, "CR failed (%u lanes, bw=0x%02x), skipping EQ\n",
				 lanes, bw_code);
		}

		/* 6. End training (normal scrambled data) */
		dp_set_training_pattern(dp, 0);
		pat = 0x00;
		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00102, 1, &pat, NULL, false);

		return (cr_ok && eq_ok) ? 0 : -EIO;
	}
}

static void dp_drm_stop_hw(struct exynos9820_dp_aux *dp);

static ssize_t train_link_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);
	unsigned int sbu_sel = 0, lanes = 4, bw_code = 0x0a;
	int ret;

	if (sscanf(buf, "%u %u %x", &sbu_sel, &lanes, &bw_code) < 1)
		return -EINVAL;
	mutex_lock(&dp->lock);
	dp_drm_stop_hw(dp);
	ret = dp_train_link(dp, sbu_sel, lanes, bw_code);
	mutex_unlock(&dp->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(train_link);

static ssize_t probe_aux_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);
	unsigned int sbu_sel = 0, pn_inv = 0;
	u32 val;
	int ret;

	if (sscanf(buf, "%u %u", &sbu_sel, &pn_inv) < 1)
		return -EINVAL;

	if (dp->sbu_sw_sel)
		gpiod_set_value(dp->sbu_sw_sel, !!sbu_sel);
	if (dp->aux_sw_oe) {
		gpiod_set_value(dp->aux_sw_oe, 0); /* active-low enable */
		msleep(50);
	}

	/* Enable DP AUX and link common/SST1 blocks */
	val = readl(dp->link + DP_SYSTEM_COMMON_FUNCTION_ENABLE);
	val |= DP_PCS_FUNC_EN | DP_AUX_FUNC_EN;
	writel(val, dp->link + DP_SYSTEM_COMMON_FUNCTION_ENABLE);

	val = readl(dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);
	val |= DP_SST1_VIDEO_FUNC_EN;
	writel(val, dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);

	val = readl(dp->link + DP_SYSTEM_SW_FUNCTION_ENABLE);
	val |= DP_SW_FUNC_EN;
	writel(val, dp->link + DP_SYSTEM_SW_FUNCTION_ENABLE);

	val = readl(dp->link + DP_AUX_CONTROL);
	val &= ~DP_AUX_REPLY_TIMER_MODE_MASK;
	val |= DP_AUX_TIMEOUT_1800US;
	if (pn_inv)
		val |= DP_AUX_PN_INV;
	else
		val &= ~DP_AUX_PN_INV;
	writel(val, dp->link + DP_AUX_CONTROL);

	msleep(20);

	dp->dpcd_valid = false;
	dp->edid_valid = false;

	ret = dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00000, 16,
			  NULL, dp->dpcd, false);
	if (!ret) {
		dp->dpcd_valid = true;
		dev_info(dev, "DPCD (sbu=%u pn_inv=%u): %*ph\n",
			 sbu_sel, pn_inv, 16, dp->dpcd);

		ret = dp_edid_read_block0(dp, dp->edid);
		if (!ret) {
			dp->edid_valid = true;
			dev_info(dev, "EDID hdr: %*ph\n", 16, dp->edid);
		} else {
			dev_info(dev, "EDID read failed: %d\n", ret);
		}
	} else {
		dev_info(dev, "DPCD read failed (sbu=%u pn_inv=%u): %d mon1=0x%08x mon2=0x%08x\n",
			 sbu_sel, pn_inv, ret,
			 readl(dp->link + DP_AUX_MONITOR_1),
			 readl(dp->link + DP_AUX_MONITOR_2));
	}

	return count;
}
static DEVICE_ATTR_WO(probe_aux);

static ssize_t bist_1080p_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);
	unsigned int mode = 1;
	u32 val;

	if (kstrtouint(buf, 0, &mode))
		return -EINVAL;

	if (!mode) {
		writel(0, dp->link + 0x5404); /* SST1_VIDEO_ENABLE */
		writel(0, dp->link + 0x5450); /* SST1_VIDEO_BIST_CONTROL */
		dev_info(dev, "DP BIST stopped\n");
		return count;
	}

	/* 1920x1080@60Hz RGB 8bpc VESA range, positive sync (matches Xreal Air EDID) */
	writel((1u << 4) | (0u << 2) | (0u << 1) | (0u << 0), dp->link + 0x5400);
	writel(2200, dp->link + 0x5414); /* H total */
	writel(1125, dp->link + 0x5418); /* V total */
	writel(88,   dp->link + 0x541c); /* H front porch */
	writel(148,  dp->link + 0x5420); /* H back porch */
	writel(1920, dp->link + 0x5424); /* H active */
	writel(4,    dp->link + 0x5428); /* V front porch */
	writel(36,   dp->link + 0x542c); /* V back porch */
	writel(1080, dp->link + 0x5430); /* V active */

	/* MVID / NVID for 148.5 MHz pixel clock / 270 MHz HBR link clock */
	writel(74250,  dp->link + 0x5044); /* SST1_MVID_MASTER_MODE */
	writel(270000, dp->link + 0x5048); /* SST1_NVID_MASTER_MODE */
	val = readl(dp->link + 0x5000);    /* SST1_MAIN_CONTROL */
	val |= BIT(11) | BIT(5);           /* MVID_MODE | ENHANCED_MODE */
	val &= ~BIT(6);                    /* VIDEO_MODE = 0 (BIST/master) */
	writel(val, dp->link + 0x5000);
	writel(148500, dp->link + 0x504c); /* SST1_MVID_SFR_CONFIGURE */
	writel(270000, dp->link + 0x5050); /* SST1_NVID_SFR_CONFIGURE */

	/* Active symbol / TU size for 4-lane HBR, 24bpp, 148.5 MHz -> 13.2 */
	writel(1, dp->link + 0x5104);         /* ACTIVE_SYMBOL_MODE_CONTROL */
	writel(1, dp->link + 0x508c);         /* THRESHOLD_SEL_FEC_OFF */
	writel(13, dp->link + 0x5080);        /* INTEGER_FEC_OFF */
	writel(200000000, dp->link + 0x5084); /* FRACTION_FEC_OFF */
	writel(9, dp->link + 0x5088);         /* THRESHOLD_FEC_OFF */

	/* Internal master timing generator + unmute */
	writel(1, dp->link + 0x5408); /* SST1_VIDEO_MASTER_TIMING_GEN */
	writel(0, dp->link + 0x540c); /* SST1_VIDEO_MUTE */

	/* Force stream valid + enable BIST pattern */
	val = readl(dp->link + 0x5400);
	val |= BIT(9) | BIT(8); /* STRM_VALID_FORCE | STRM_VALID_CTRL */
	writel(val, dp->link + 0x5400);
	if (mode == 3) {
		writel(0x000, dp->link + 0x5454); /* R */
		writel(0x000, dp->link + 0x5458); /* G */
		writel(0x3ff, dp->link + 0x545c); /* B (10-bit field) */
		writel(BIT(4) | BIT(3), dp->link + 0x5450); /* USER_DATA_EN | BIST_EN */
	} else if (mode == 4) {
		/* CTS_BIST_EN | CTS_BIST_TYPE=2 (color square VESA) | BIST_EN */
		writel(BIT(17) | (2u << 15) | BIT(3), dp->link + 0x5450);
	} else {
		/* mode=1: color bars, mode=2: type 1 */
		writel(BIT(3) | ((mode - 1) & 3), dp->link + 0x5450);
	}

	/* 1080p60 RGB VIC=16 AVI InfoFrame */
	writel((16u << 24) | (0x08u << 8) | 0x10u, dp->link + 0x5c40); /* DB1..DB4 */
	writel(0, dp->link + 0x5c44);
	writel(0, dp->link + 0x5c48);
	writel(0, dp->link + 0x5c4c);
	val = readl(dp->link + 0x5c04);
	writel(val | BIT(2), dp->link + 0x5c04); /* AVI_INFO_UPDATE */
	val = readl(dp->link + 0x5c08);
	writel(val | BIT(2), dp->link + 0x5c08); /* AVI_INFO_SEND */

	{
		u8 pwr_on = 0x01; /* D0 normal operation */

		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00600, 1,
			    &pwr_on, NULL, false);
	}

	writel(1, dp->link + 0x5404); /* SST1_VIDEO_ENABLE */
	msleep(50);

	{
		u8 st[8] = {}, pwr = 0xff;
		int r1 = dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00200, 8, NULL, st, false);
		int r2 = dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00600, 1, NULL, &pwr, false);

		dev_info(dev, "DP 1080p60 BIST (mode=%u) clk=0x%08x pcs=0x%08x main=0x%08x ctrl=0x%08x bist=0x%08x fsm=0x%08x mapi=0x%08x mvid_mon=0x%08x\n",
			 mode, readl(dp->link + 0x0008), readl(dp->link + 0x3000),
			 readl(dp->link + 0x5000), readl(dp->link + 0x5400),
			 readl(dp->link + 0x5450), readl(dp->link + 0x5460),
			 readl(dp->link + 0x5464), readl(dp->link + 0x5054));
		dev_info(dev, "DP BIST cfg: mvid=%u nvid=%u tu=%u.%09u %ux%u (%ux%u)\n",
			 readl(dp->link + 0x5044), readl(dp->link + 0x5048),
			 readl(dp->link + 0x5080), readl(dp->link + 0x5084),
			 readl(dp->link + 0x5424), readl(dp->link + 0x5430),
			 readl(dp->link + 0x5414), readl(dp->link + 0x5418));
		dev_info(dev, "DP BIST sink: r200=%d [%*ph] r600=%d pwr=0x%02x\n",
			 r1, 8, st, r2, pwr);
	}

	/* Internal standalone lane CRC check (proves whether DP TX emits frames) */
	writel(0x135e0000, dp->link + 0x3104);
	writel(0x135e0000, dp->link + 0x3108);
	writel(0x135e0000, dp->link + 0x310c);
	writel(0x135e0000, dp->link + 0x3110);
	writel(0x000f, dp->link + 0x3100);
	msleep(25);
	writel(BIT(13) | 0x000f, dp->link + 0x3100);
	writel(0x000f, dp->link + 0x3100);
	msleep(45);
	dev_info(dev, "DP SA_CRC: ctrl=0x%08x ln0=0x%04x ln1=0x%04x ln2=0x%04x ln3=0x%04x\n",
		 readl(dp->link + 0x3100),
		 readl(dp->link + 0x3104) & 0xffff,
		 readl(dp->link + 0x3108) & 0xffff,
		 readl(dp->link + 0x310c) & 0xffff,
		 readl(dp->link + 0x3110) & 0xffff);
	writel(0, dp->link + 0x3100);
	return count;
}
static DEVICE_ATTR_WO(bist_1080p);

static ssize_t decon_1080p_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);
	unsigned int color = 1; /* 0=stop, 1=red, 2=green, 3=blue */
	void __iomem *decon0, *decon2;
	u32 val, r = 0, g = 0, b = 0, fcnt0, fcnt1;
	int i;

	if (kstrtouint(buf, 0, &color))
		return -EINVAL;

	decon0 = ioremap(0x19030000, 0x2000);
	decon2 = ioremap(0x19050000, 0x2000);
	if (!decon0 || !decon2) {
		if (decon0)
			iounmap(decon0);
		if (decon2)
			iounmap(decon2);
		return -ENOMEM;
	}

	if (!color) {
		writel(0, dp->link + 0x5404); /* SST1_VIDEO_ENABLE */
		writel(0, decon2 + 0x0000);   /* GLOBAL_CONTROL */
		writel(BIT(31), decon2 + 0x0060);
		val = readl(dp->link + 0x001c);
		writel(val & ~BIT(4), dp->link + 0x001c); /* SST1_LH_PWR_ON = 0 */
		dev_info(dev, "DP DECON2 stopped\n");
		iounmap(decon2);
		iounmap(decon0);
		return count;
	}

	if (color == 1)
		r = 0x3ff;
	else if (color == 2)
		g = 0x3ff;
	else
		b = 0x3ff;

	/* Stop DP + DECON2 cleanly and wait for RUN_STATUS=0 (max 30ms) */
	writel(0, dp->link + 0x5404);
	writel(0, decon2 + 0x0000);
	writel(BIT(31), decon2 + 0x0060);
	for (i = 0; i < 300; i++) {
		if (!(readl(decon2 + 0x0000) & BIT(4)))
			break;
		udelay(100);
	}
	val = readl(dp->link + 0x001c);
	writel(val & ~BIT(4), dp->link + 0x001c); /* drop LH_PWR_ON cleanly */
	udelay(50);

	/* Route DECON2 (DECON_T) -> DP0 */
	val = readl(decon0 + 0x0270); /* DP_CONNECTION_CONTROL */
	val = (val & ~0x7u) | 2u;     /* DP_CONNECTION_SEL_DP0(2) */
	writel(val, decon0 + 0x0270);
	/* decon_reg_set_te_qactive_pll_mode(2, 1): sets BIT(28) on DECON0! */
	writel(readl(decon0 + 0x00f0) | BIT(28), decon0 + 0x00f0);

	/* Clear DECON2 internal clock gates & QACTIVE */
	writel(0, decon2 + 0x00f0);
	/* DECON2 12K FIFO: SRAM1 | SRAM2 | SRAM3 (DECON0 keeps SRAM0) */
	writel(0x01110000, decon2 + 0x0030);
	/* DECON_OUT_DP uses DECON_VIDEO_MODE + DECON_HW_TRIG (HW_TRIG_EN = BIT(0)) */
	writel(BIT(0), decon2 + 0x0070);
	/* Enable frame-start/done/extra IRQ pending visibility */
	writel(BIT(13) | BIT(12) | BIT(4) | BIT(0), decon2 + 0x0040);
	/* Clear pending interrupts */
	writel(~0u, decon2 + 0x004c);
	writel(~0u, decon2 + 0x0050);

	/* Configure DECON2 for 1920x1080 video mode, WIN0 solid colormap -> OUTFIFO0 -> DP_IF */
	writel(0, decon2 + 0x0000);                 /* video mode, 8bpc */
	writel(0x008, decon2 + 0x0230);             /* DECON2_NOCOMP_OUTFIFO0_DPIF */
	writel((1080u << 16) | 1920u, decon2 + 0x00a0); /* SCALED_SIZE */
	writel((1080u << 16) | 1920u, decon2 + 0x0120); /* OUTFIFO_SIZE_0 */
	writel(0x5, decon2 + 0x012c);                   /* OUTFIFO_TH_1H_F */
	writel(0, decon2 + 0x0130);                     /* OUTFIFO_DATA_ORDER: RGB */
	writel((1080u << 16) | 1920u, decon2 + 0x0200); /* BLENDER_BG_SIZE */
	writel((0xffu << 16) | r, decon2 + 0x0208);     /* BLENDER_BG_COLOR_0 (A,R) */
	writel((g << 16) | b, decon2 + 0x020c);         /* BLENDER_BG_COLOR_1 (G,B) */

	/* Window 0 solid colormap (no DMA/IOMMU needed) */
	writel((0xffu << 24) | (0xffu << 16) | (1u << 8), decon2 + 0x1000); /* COPY */
	writel(0, decon2 + 0x1008);                                         /* START (0,0) */
	writel((1079u << 16) | 1919u, decon2 + 0x100c);                     /* END (1919,1079) */
	writel((0xffu << 16) | r, decon2 + 0x1010);                         /* WIN_COLORMAP_0 */
	writel((g << 16) | b, decon2 + 0x1014);                             /* WIN_COLORMAP_1 */
	writel(BIT(1) | BIT(0), decon2 + 0x0214);                           /* WIN0_MAPCOLOR_EN | WIN0_EN */
	writel(BIT(31) | BIT(0), decon2 + 0x0060);                          /* SHADOW_GLOBAL | WIN0 */

	/* Configure DP SST1 for external DECON2 video mode */
	writel((1u << 4), dp->link + 0x5400); /* RGB 8bpc VESA, no STRM_VALID_FORCE */
	writel(2200, dp->link + 0x5414);
	writel(1125, dp->link + 0x5418);
	writel(88,   dp->link + 0x541c);
	writel(148,  dp->link + 0x5420);
	writel(1920, dp->link + 0x5424);
	writel(4,    dp->link + 0x5428);
	writel(36,   dp->link + 0x542c);
	writel(1080, dp->link + 0x5430);
	writel(74250,  dp->link + 0x5044);
	writel(270000, dp->link + 0x5048);
	writel(148500, dp->link + 0x504c);
	writel(270000, dp->link + 0x5050);
	val = readl(dp->link + 0x5000);
	val |= BIT(11) | BIT(5);          /* MVID_MODE | ENHANCED_MODE */
	val &= ~BIT(6);                   /* VIDEO_MODE = 0 (matches vendor displayport_reg.c:1497) */
	writel(val, dp->link + 0x5000);
	writel(1, dp->link + 0x5104);
	writel(1, dp->link + 0x508c);
	writel(13, dp->link + 0x5080);
	writel(200000000, dp->link + 0x5084);
	writel(9, dp->link + 0x5088);
	writel(0, dp->link + 0x5450); /* BIST off */
	writel(1, dp->link + 0x5408); /* SST1_VIDEO_MASTER_TIMING_GEN */
	writel(0, dp->link + 0x540c); /* unmute */

	/* 1080p60 RGB VIC=16 AVI InfoFrame */
	writel((16u << 24) | (0x08u << 8) | 0x10u, dp->link + 0x5c40);
	writel(0, dp->link + 0x5c44);
	writel(0, dp->link + 0x5c48);
	writel(0, dp->link + 0x5c4c);
	writel(readl(dp->link + 0x5c04) | BIT(2), dp->link + 0x5c04);
	writel(readl(dp->link + 0x5c08) | BIT(2), dp->link + 0x5c08);

	/* LH P-channel power handshake between DECON2 and DP0 */
	for (i = 0; i < 20000; i++) {
		val = readl(dp->link + 0x001c);
		writel(val | BIT(4), dp->link + 0x001c);
		udelay(1);
		if (readl(dp->link + 0x001c) & BIT(5))
			break;
	}

	/* Start DECON2 + DP video */
	fcnt0 = readl(decon2 + 0x02a0);
	writel(BIT(1) | BIT(0), decon2 + 0x0000);
	writel(BIT(31) | BIT(0), decon2 + 0x0060);
	writel(1, dp->link + 0x5404);
	msleep(120);
	fcnt1 = readl(decon2 + 0x02a0);

	/* Quick SA_CRC check on DECON2->DP0 frames */
	writel(0x135e0000, dp->link + 0x3104);
	writel(0x135e0000, dp->link + 0x3108);
	writel(0x135e0000, dp->link + 0x310c);
	writel(0x135e0000, dp->link + 0x3110);
	writel(0x000f, dp->link + 0x3100);
	msleep(25);
	writel(BIT(13) | 0x000f, dp->link + 0x3100);
	writel(0x000f, dp->link + 0x3100);
	msleep(45);

	{
		u8 st[8] = {}, pwr = 0xff;
		int r1 = dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00200, 8, NULL, st, false);

		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00600, 1, NULL, &pwr, false);

		dev_info(dev, "DP DECON2 (color=%u) lh=%d sst1=0x%08x dpconn=0x%08x gctl=0x%08x shd=0x%08x trig=0x%08x dpath2=0x%08x fcnt=%u->%u int=0x%08x eint=0x%08x\n",
			 color, i, readl(dp->link + 0x001c),
			 readl(decon0 + 0x0270), readl(decon2 + 0x0000),
			 readl(decon2 + 0x0060), readl(decon2 + 0x0070),
			 readl(decon2 + 0x0230), fcnt0, fcnt1,
			 readl(decon2 + 0x004c), readl(decon2 + 0x0050));
		dev_info(dev, "DP DECON2 dp: main=0x%08x ctrl=0x%08x fsm=0x%08x mapi=0x%08x mvid_mon=0x%08x crc=%04x/%04x/%04x/%04x r200=%d [%*ph] pwr=0x%02x\n",
			 readl(dp->link + 0x5000), readl(dp->link + 0x5400),
			 readl(dp->link + 0x5460), readl(dp->link + 0x5464),
			 readl(dp->link + 0x5054),
			 readl(dp->link + 0x3104) & 0xffff,
			 readl(dp->link + 0x3108) & 0xffff,
			 readl(dp->link + 0x310c) & 0xffff,
			 readl(dp->link + 0x3110) & 0xffff,
			 r1, 8, st, pwr);
	}
	writel(0, dp->link + 0x3100);

	iounmap(decon2);
	iounmap(decon0);
	return count;
}
static DEVICE_ATTR_WO(decon_1080p);

static void dp_draw_test_pattern(u32 *fb, u32 w, u32 h)
{
	u32 x, y;

	for (y = 0; y < h; y++) {
		u32 *row = fb + y * w;
		bool border_y = (y < 16 || y >= h - 16);

		for (x = 0; x < w; x++) {
			u32 c;

			if (border_y || x < 16 || x >= w - 16) {
				c = 0x00d0d0d0; /* light gray/white border */
			} else if (x >= w / 2 - 80 && x < w / 2 + 80 &&
				   y >= h / 2 - 80 && y < h / 2 + 80) {
				c = 0x00e0e0e0; /* center white box */
			} else if (y >= h - 120 && y < h - 40) {
				u32 g = (x * 200) / w;
				c = (g << 16) | (g << 8) | g; /* grayscale bar */
			} else if (y < h / 2) {
				c = (x < w / 2) ? 0x00b02020 : 0x0020b020; /* red | green */
			} else {
				c = (x < w / 2) ? 0x002020b0 : 0x00b0b020; /* blue | yellow */
			}

			/* Diagonal crosshair */
			{
				s32 d1 = (s32)x - (s32)(y * w / h);
				s32 d2 = (s32)(w - 1 - x) - (s32)(y * w / h);
				if (d1 >= -3 && d1 <= 3)
					c = 0x00e0e0e0;
				else if (d2 >= -3 && d2 <= 3)
					c = 0x00e0e0e0;
			}
			row[x] = c;
		}
	}
}

static ssize_t decon_fb_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);
	unsigned int en = 1;
	void __iomem *decon0, *decon2, *dma_base, *idma, *dpp;
	u32 val, fcnt0, fcnt1, ch, idma_off, dpp_off;
	int i;

	if (kstrtouint(buf, 0, &en))
		return -EINVAL;

	if (en == 2) {
		ch = 4; idma_off = 0x3000; dpp_off = 0x3000; /* VG (AXI Port 2) */
	} else {
		ch = 2; idma_off = 0x2000; dpp_off = 0x2000; /* GF1 (AXI Port 1) */
	}
	if (en == 3) {
		struct arm_smccc_res res = {};
		arm_smccc_smc(0x82002010, 0, 4 /* PROT_GF1 */, 0 /* disable */,
			      0, 0, 0, 0, &res);
		dev_info(dev, "DP DECON2 FB SMC_PROTECTION_SET(PROT_GF1, 0) -> 0x%lx\n",
			 res.a0);
	}

	decon0 = ioremap(0x19030000, 0x2000);
	decon2 = ioremap(0x19050000, 0x2000);
	dma_base = ioremap(0x19070000, 0x7000);
	dpp = ioremap(0x19020000 + dpp_off, 0x1000);
	if (!decon0 || !decon2 || !dma_base || !dpp) {
		if (dpp)
			iounmap(dpp);
		if (dma_base)
			iounmap(dma_base);
		if (decon2)
			iounmap(decon2);
		if (decon0)
			iounmap(decon0);
		return -ENOMEM;
	}
	idma = dma_base + idma_off;

	if (!en) {
		writel(0, dp->link + 0x5404);
		writel(0, decon2 + 0x0000);
		writel(BIT(31), decon2 + 0x0060);
		for (i = 0; i < 300; i++) {
			if (!(readl(decon2 + 0x0000) & BIT(4)))
				break;
			udelay(100);
		}
		val = readl(dp->link + 0x001c);
		writel(val & ~BIT(4), dp->link + 0x001c);
		dev_info(dev, "DP DECON2 FB stopped\n");
		iounmap(dpp);
		iounmap(dma_base);
		iounmap(decon2);
		iounmap(decon0);
		return count;
	}

	if (!dp->fb_vaddr) {
		size_t sz = 1920 * 1080 * 4;
		phys_addr_t fb_phys = 0xcb000000; /* upper half of 32MB cont_splash_mem (no-map) */

		dp->fb_vaddr = memremap(fb_phys, sz, MEMREMAP_WC);
		if (!dp->fb_vaddr) {
			dev_err(dev, "DP DECON2 FB memremap(%pa, %zu) failed\n",
				&fb_phys, sz);
			iounmap(dpp);
			iounmap(dma_base);
			iounmap(decon2);
			iounmap(decon0);
			return -ENOMEM;
		}
		dp->fb_dma = fb_phys;
		dp->fb_size = sz;
		dp->fb_dev = dev;
		dev_info(dev, "DP DECON2 FB mapped %zu bytes at phys=%pa (cont_splash_mem+16M)\n",
			 sz, &fb_phys);
	}

	dp_draw_test_pattern(dp->fb_vaddr, 1920, 1080);
	dma_wmb();

	/* Stop DP + DECON2 cleanly and wait for RUN_STATUS=0 (max 30ms) */
	writel(0, dp->link + 0x5404);
	writel(0, decon2 + 0x0000);
	writel(BIT(31), decon2 + 0x0060);
	for (i = 0; i < 300; i++) {
		if (!(readl(decon2 + 0x0000) & BIT(4)))
			break;
		udelay(100);
	}
	val = readl(dp->link + 0x001c);
	writel(val & ~BIT(4), dp->link + 0x001c);
	udelay(50);

	/* Reset & init IDMA_GF1 (0x19072000) + DPP_GF1 (0x19022000) */
	writel((readl(idma + 0x0004) & ~(0x3fbu << 1)) | (0x3fbu << 16), idma + 0x0004);
	writel((readl(dpp + 0x0004) & ~(0x21u << 1)) | (0x21u << 16), dpp + 0x0004);
	writel(readl(idma + 0x0000) | BIT(24), idma + 0x0000); /* IDMA_SRESET */
	writel(readl(dpp + 0x0000) | BIT(24), dpp + 0x0000);   /* DPP_SRSET */
	for (i = 0; i < 5000; i++) {
		if (!(readl(idma + 0x0000) & BIT(24)) &&
		    !(readl(dpp + 0x0000) & BIT(24)))
			break;
		udelay(10);
	}
	writel(BIT(0), idma + 0x0004);                         /* IDMA_IRQ_ENABLE */
	writel(readl(idma + 0x0000) & ~BIT(9), idma + 0x0000); /* ungate IDMA */
	writel(0x44444444, dma_base + 0x0070);                 /* QOS_LUT07_00 */
	writel(0x44444444, dma_base + 0x0074);                 /* QOS_LUT15_08 */
	writel(0, idma + 0x0058);                              /* IDMA_DYNAMIC_GATING_EN */
	writel(0xffu << 24, idma + 0x000c);                    /* IDMA_OUT_FRAME_ALPHA(0xff) */
	writel(0x02000000u | (4u << 11), idma + 0x0008);      /* IDMA_IC_MAX | XRGB8888 (match GF0) */
	writel((1080u << 16) | 1920u, idma + 0x0010);          /* IDMA_SRC_SIZE */
	writel(0, idma + 0x0014);                              /* IDMA_SRC_OFFSET */
	writel((1080u << 16) | 1920u, idma + 0x0018);          /* IDMA_IMG_SIZE */
	writel(lower_32_bits(dp->fb_dma), idma + 0x0040);      /* IDMA_IN_BASE_ADDR_Y */

	writel(BIT(0), dpp + 0x0004);                          /* DPP_IRQ_ENABLE */
	writel(readl(dpp + 0x0000) & ~(0x7u << 8), dpp + 0x0000); /* ungate DPP */
	writel(0, dpp + 0x0a54);                               /* DPP_DYNAMIC_GATING_EN */
	writel(0, dpp + 0x0d00);                               /* DPP_LINECNT_CON */
	writel(0, dpp + 0x0008);                               /* DPP_IN_CON: ARGB8888 */
	writel((1080u << 16) | 1920u, dpp + 0x0018);           /* DPP_IMG_SIZE */

	/* Route DECON2 -> DP0 */
	val = readl(decon0 + 0x0270);
	val = (val & ~0x7u) | 2u;
	writel(val, decon0 + 0x0270);
	writel(readl(decon0 + 0x00f0) | BIT(28), decon0 + 0x00f0);

	writel(0, decon2 + 0x00f0);
	writel(0x01110000, decon2 + 0x0030);
	writel(BIT(0), decon2 + 0x0070);
	writel(BIT(13) | BIT(12) | BIT(4) | BIT(0), decon2 + 0x0040);
	writel(~0u, decon2 + 0x004c);
	writel(~0u, decon2 + 0x0050);

	writel(0, decon2 + 0x0000);
	writel(0x008, decon2 + 0x0230);
	writel((1080u << 16) | 1920u, decon2 + 0x00a0);
	writel((1080u << 16) | 1920u, decon2 + 0x0120);
	writel(0x5, decon2 + 0x012c);
	writel(0, decon2 + 0x0130);
	writel((1080u << 16) | 1920u, decon2 + 0x0200);
	writel(0xffu << 16, decon2 + 0x0208); /* BG black */
	writel(0, decon2 + 0x020c);

	/*
	 * On Exynos9820, all shared blender window regs (WIN_CONTROL_0/1,
	 * WIN_START, WIN_END, WIN_START_TIME) live in DECON0 (0x19031000),
	 * NOT DECON2 (vendor decon_reg.c:1912-1916)!
	 * WIN0_EN (0x0214), WIN0_CHMAP (0x0218) and WIN_COLORMAP live in DECON2.
	 * DECON0 uses WIN5, so WIN0 is free.
	 */
	val = readl(decon2 + 0x0218);
	val = (val & ~0x7u) | ch;
	writel(val, decon2 + 0x0218);                          /* WIN0_CHMAP on DECON2 */
	writel((0xffu << 24) | (0xffu << 16) | (1u << 8), decon0 + 0x1000); /* WIN0 COPY on DECON0 */
	writel(0, decon0 + 0x1008);                            /* START (0,0) on DECON0 */
	writel((1079u << 16) | 1919u, decon0 + 0x100c);        /* END (1919,1079) on DECON0 */
	writel(0, decon0 + 0x1018);                            /* START_TIME on DECON0 */
	writel(BIT(0), decon2 + 0x0214);                       /* WIN0_EN (no MAPCOLOR) on DECON2 */
	writel(BIT(0), decon0 + 0x0060);                       /* SHADOW WIN0 on DECON0 */
	writel(BIT(31) | BIT(0), decon2 + 0x0060);             /* SHADOW_GLOBAL | WIN0 on DECON2 */

	/* Configure DP SST1 for external DECON2 video mode */
	writel((1u << 4), dp->link + 0x5400);
	writel(2200, dp->link + 0x5414);
	writel(1125, dp->link + 0x5418);
	writel(88,   dp->link + 0x541c);
	writel(148,  dp->link + 0x5420);
	writel(1920, dp->link + 0x5424);
	writel(4,    dp->link + 0x5428);
	writel(36,   dp->link + 0x542c);
	writel(1080, dp->link + 0x5430);
	writel(74250,  dp->link + 0x5044);
	writel(270000, dp->link + 0x5048);
	writel(148500, dp->link + 0x504c);
	writel(270000, dp->link + 0x5050);
	val = readl(dp->link + 0x5000);
	val |= BIT(11) | BIT(5);
	val &= ~BIT(6);
	writel(val, dp->link + 0x5000);
	writel(1, dp->link + 0x5104);
	writel(1, dp->link + 0x508c);
	writel(13, dp->link + 0x5080);
	writel(200000000, dp->link + 0x5084);
	writel(9, dp->link + 0x5088);
	writel(0, dp->link + 0x5450);
	writel(1, dp->link + 0x5408);
	writel(0, dp->link + 0x540c);

	/* 1080p60 RGB VIC=16 AVI InfoFrame */
	writel((16u << 24) | (0x08u << 8) | 0x10u, dp->link + 0x5c40);
	writel(0, dp->link + 0x5c44);
	writel(0, dp->link + 0x5c48);
	writel(0, dp->link + 0x5c4c);
	writel(readl(dp->link + 0x5c04) | BIT(2), dp->link + 0x5c04);
	writel(readl(dp->link + 0x5c08) | BIT(2), dp->link + 0x5c08);

	/* LH P-channel power handshake */
	for (i = 0; i < 20000; i++) {
		val = readl(dp->link + 0x001c);
		writel(val | BIT(4), dp->link + 0x001c);
		udelay(1);
		if (readl(dp->link + 0x001c) & BIT(5))
			break;
	}

	/* Start DECON2 + DP video */
	fcnt0 = readl(decon2 + 0x02a0);
	writel(BIT(1) | BIT(0), decon2 + 0x0000);
	writel(BIT(31) | BIT(0), decon2 + 0x0060);
	writel(1, dp->link + 0x5404);
	msleep(120);
	fcnt1 = readl(decon2 + 0x02a0);

	/* Quick SA_CRC check */
	writel(0x135e0000, dp->link + 0x3104);
	writel(0x135e0000, dp->link + 0x3108);
	writel(0x135e0000, dp->link + 0x310c);
	writel(0x135e0000, dp->link + 0x3110);
	writel(0x000f, dp->link + 0x3100);
	msleep(25);
	writel(BIT(13) | 0x000f, dp->link + 0x3100);
	writel(0x000f, dp->link + 0x3100);
	msleep(45);

	{
		u8 st[8] = {}, pwr = 0xff;
		int r1 = dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00200, 8, NULL, st, false);

		dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00600, 1, NULL, &pwr, false);

		dev_info(dev, "DP DECON2 FB dma=%pad(%s) chmap=0x%08x idma_en=0x%08x idma_irq=0x%08x idma_err=0x%08x dpp_en=0x%08x dpp_irq=0x%08x dpp_err=0x%08x\n",
			 &dp->fb_dma, dev_name(dp->fb_dev),
			 readl(decon2 + 0x0218), readl(idma + 0x0000),
			 readl(idma + 0x0004), readl(idma + 0x0870),
			 readl(dpp + 0x0000), readl(dpp + 0x0004),
			 readl(dpp + 0x0d08));
		dev_info(dev, "DP DECON2 FB gctl=0x%08x shd=0x%08x fcnt=%u->%u int=0x%08x eint=0x%08x mapi=0x%08x crc=%04x/%04x/%04x/%04x r200=%d [%*ph] pwr=0x%02x\n",
			 readl(decon2 + 0x0000), readl(decon2 + 0x0060),
			 fcnt0, fcnt1, readl(decon2 + 0x004c),
			 readl(decon2 + 0x0050), readl(dp->link + 0x5464),
			 readl(dp->link + 0x3104) & 0xffff,
			 readl(dp->link + 0x3108) & 0xffff,
			 readl(dp->link + 0x310c) & 0xffff,
			 readl(dp->link + 0x3110) & 0xffff,
			 r1, 8, st, pwr);
	}
	writel(0, dp->link + 0x3100);

	iounmap(dpp);
	iounmap(dma_base);
	iounmap(decon2);
	iounmap(decon0);
	return count;
}
static DEVICE_ATTR_WO(decon_fb);

static ssize_t dp_diag_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);
	void __iomem *decon2;
	u32 f0 = 0, f1 = 0, m0, m1;
	int len = 0;

	decon2 = ioremap(0x19050000, 0x2000);
	if (decon2) {
		f0 = readl(decon2 + 0x02a0);
		msleep(1000);
		f1 = readl(decon2 + 0x02a0);
		iounmap(decon2);
	}

	m0 = readl(dp->link + 0x5000);
	writel(m0 | BIT(11) | BIT(5), dp->link + 0x5000);
	m1 = readl(dp->link + 0x5000);

	len += sysfs_emit_at(buf, len,
		"decon2_fps=%u (fcnt %u -> %u in 1s)\n", f1 - f0, f0, f1);
	len += sysfs_emit_at(buf, len,
		"sys: sw=0x%08x cmn=0x%08x sst1=0x%08x clk=0x%08x lane=0x%08x pll=0x%08x\n",
		readl(dp->link + 0x0014), readl(dp->link + 0x0018),
		readl(dp->link + 0x001c), readl(dp->link + 0x0008),
		readl(dp->link + 0x0010), readl(dp->link + 0x002c));
	len += sysfs_emit_at(buf, len,
		"main: before=0x%08x after_set_b11=0x%08x fifo=0x%08x mvid_ctl=0x%08x\n",
		m0, m1, readl(dp->link + 0x5004), readl(dp->link + 0x5040));
	len += sysfs_emit_at(buf, len,
		"mvid: master=%u/%u sfr=%u/%u mon=0x%08x\n",
		readl(dp->link + 0x5044), readl(dp->link + 0x5048),
		readl(dp->link + 0x504c), readl(dp->link + 0x5050),
		readl(dp->link + 0x5054));
	len += sysfs_emit_at(buf, len,
		"tu: mode=0x%08x sel=0x%08x int=%u frac=%u thr=%u\n",
		readl(dp->link + 0x5104), readl(dp->link + 0x508c),
		readl(dp->link + 0x5080), readl(dp->link + 0x5084),
		readl(dp->link + 0x5088));
	len += sysfs_emit_at(buf, len,
		"vid: ctrl=0x%08x en=0x%08x mtg=0x%08x mute=0x%08x fth=0x%08x bist=0x%08x fsm=0x%08x mapi=0x%08x\n",
		readl(dp->link + 0x5400), readl(dp->link + 0x5404),
		readl(dp->link + 0x5408), readl(dp->link + 0x540c),
		readl(dp->link + 0x5410), readl(dp->link + 0x5450),
		readl(dp->link + 0x5460), readl(dp->link + 0x5464));
	{
		void __iomem *d0 = ioremap(0x19030000, 0x2000);
		void __iomem *d2 = ioremap(0x19050000, 0x2000);
		void __iomem *dma = ioremap(0x19070000, 0x4000);
		void __iomem *dpp0 = ioremap(0x19021000, 0x1000);
		void __iomem *dpp = ioremap(0x19022000, 0x1000);

		if (d0 && d2) {
			len += sysfs_emit_at(buf, len,
				"d0: gctl=0x%08x win_en=0x%08x chmap=0x%08x dpconn=0x%08x dpath=0x%08x sram=0x%08x qos=0x%08x/%08x\n",
				readl(d0 + 0x0000), readl(d0 + 0x0214), readl(d0 + 0x0218),
				readl(d0 + 0x0270), readl(d0 + 0x0230), readl(d0 + 0x0030),
				dma ? readl(dma + 0x0070) : 0, dma ? readl(dma + 0x0074) : 0);
			len += sysfs_emit_at(buf, len,
				"d2: gctl=0x%08x int=0x%08x eint=0x%08x win_en=0x%08x chmap=0x%08x w0=%08x/%08x/%08x\n",
				readl(d2 + 0x0000), readl(d2 + 0x004c), readl(d2 + 0x0050),
				readl(d2 + 0x0214), readl(d2 + 0x0218),
				readl(d2 + 0x1000), readl(d2 + 0x1008), readl(d2 + 0x100c));
			len += sysfs_emit_at(buf, len,
				"d0_w0: con=%08x start=%08x end=%08x | d0_w5: con=%08x start=%08x end=%08x | d2_trig=%08x sram=%08x th=%08x\n",
				readl(d0 + 0x1000), readl(d0 + 0x1008), readl(d0 + 0x100c),
				readl(d0 + 0x1000 + 5 * 0x30),
				readl(d0 + 0x1008 + 5 * 0x30),
				readl(d0 + 0x100c + 5 * 0x30),
				readl(d2 + 0x0070), readl(d2 + 0x0030), readl(d2 + 0x012c));
		}
		if (dma && dpp0) {
			void __iomem *id0 = dma + 0x1000;
			len += sysfs_emit_at(buf, len,
				"gf0_idma: en=0x%08x irq=0x%08x icon=0x%08x ocon=0x%08x src=0x%08x img=0x%08x base=0x%08x dg=0x%08x err=0x%08x\n",
				readl(id0 + 0x0000), readl(id0 + 0x0004), readl(id0 + 0x0008),
				readl(id0 + 0x000c), readl(id0 + 0x0010), readl(id0 + 0x0018),
				readl(id0 + 0x0040), readl(id0 + 0x0058), readl(id0 + 0x0870));
			len += sysfs_emit_at(buf, len,
				"gf0_dpp:  en=0x%08x irq=0x%08x icon=0x%08x img=0x%08x dg=0x%08x lc=0x%08x err=0x%08x\n",
				readl(dpp0 + 0x0000), readl(dpp0 + 0x0004), readl(dpp0 + 0x0008),
				readl(dpp0 + 0x0018), readl(dpp0 + 0x0a54), readl(dpp0 + 0x0d00),
				readl(dpp0 + 0x0d08));
		}
		if (dma && dpp) {
			void __iomem *id = dma + 0x2000;
			len += sysfs_emit_at(buf, len,
				"gf1_idma: en=0x%08x irq=0x%08x icon=0x%08x ocon=0x%08x src=0x%08x img=0x%08x base=0x%08x dg=0x%08x err=0x%08x\n",
				readl(id + 0x0000), readl(id + 0x0004), readl(id + 0x0008),
				readl(id + 0x000c), readl(id + 0x0010), readl(id + 0x0018),
				readl(id + 0x0040), readl(id + 0x0058), readl(id + 0x0870));
			len += sysfs_emit_at(buf, len,
				"gf1_dpp:  en=0x%08x irq=0x%08x icon=0x%08x img=0x%08x dg=0x%08x lc=0x%08x err=0x%08x\n",
				readl(dpp + 0x0000), readl(dpp + 0x0004), readl(dpp + 0x0008),
				readl(dpp + 0x0018), readl(dpp + 0x0a54), readl(dpp + 0x0d00),
				readl(dpp + 0x0d08));
		}
		if (dpp) iounmap(dpp);
		if (dpp0) iounmap(dpp0);
		if (dma) iounmap(dma);
		if (d2) iounmap(d2);
		if (d0) iounmap(d0);
	}
	return len;
}
static DEVICE_ATTR_RO(dp_diag);

static struct exynos9820_dp_aux *g_dp_aux;

static void dp_drm_stop_hw(struct exynos9820_dp_aux *dp);

extern void exynos9820_usbdrd_dp_notify(bool active, unsigned int lanes);

void exynos9820_dp_hpd_notify(bool connected, unsigned int sbu_sel,
			      unsigned int lanes);

void exynos9820_dp_hpd_notify(bool connected, unsigned int sbu_sel,
			      unsigned int lanes)
{
	struct exynos9820_dp_aux *dp = g_dp_aux;

	if (!dp)
		return;

	dp->sbu_sel = !!sbu_sel;
	if (lanes == 2 || lanes == 4)
		dp->lanes = lanes;
	dp->hpd_connected = connected;

	if (!dp->hpd_connected) {
		mutex_lock(&dp->lock);
		dp_drm_stop_hw(dp);
		mutex_unlock(&dp->lock);
		exynos9820_usbdrd_dp_notify(false, 0);
	} else {
		u32 val;

		exynos9820_usbdrd_dp_notify(true, dp->lanes);

		if (dp->sbu_sw_sel)
			gpiod_set_value(dp->sbu_sw_sel, !!dp->sbu_sel);
		if (dp->aux_sw_oe) {
			gpiod_set_value(dp->aux_sw_oe, 0);
			msleep(50);
		}
		/* Vendor displayport_reg_sw_reset() on HPD connect */
		writel(BIT(0), dp->link + 0x0004);
		for (val = 10; val > 0; val--) {
			if (!(readl(dp->link + 0x0004) & BIT(0)))
				break;
			udelay(1);
		}
		val = readl(dp->link + DP_SYSTEM_COMMON_FUNCTION_ENABLE);
		writel(val | DP_PCS_FUNC_EN | DP_AUX_FUNC_EN,
		       dp->link + DP_SYSTEM_COMMON_FUNCTION_ENABLE);
		val = readl(dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);
		writel(val | DP_SST1_VIDEO_FUNC_EN,
		       dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);
		val = readl(dp->link + DP_SYSTEM_SW_FUNCTION_ENABLE);
		writel(val | DP_SW_FUNC_EN,
		       dp->link + DP_SYSTEM_SW_FUNCTION_ENABLE);
		val = readl(dp->link + DP_AUX_CONTROL);
		val = (val & ~(DP_AUX_REPLY_TIMER_MODE_MASK | DP_AUX_PN_INV)) |
		      DP_AUX_TIMEOUT_1800US;
		writel(val, dp->link + DP_AUX_CONTROL);
		msleep(20);
	}

	dev_info(dp->dev, "DP DRM auto-HPD -> %d (sbu_sel=%u lanes=%u)\n",
		 dp->hpd_connected, dp->sbu_sel, dp->lanes);
	drm_kms_helper_hotplug_event(&dp->drm);
}
EXPORT_SYMBOL_GPL(exynos9820_dp_hpd_notify);

static ssize_t drm_hpd_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);
	unsigned int connected = 0, sbu_sel = 0, lanes = 4;

	if (sscanf(buf, "%u %u %u", &connected, &sbu_sel, &lanes) < 1)
		return -EINVAL;

	if (dp == g_dp_aux)
		exynos9820_dp_hpd_notify(!!connected, !!sbu_sel, lanes);
	return count;
}
static DEVICE_ATTR_WO(drm_hpd);

static ssize_t exynos9820_dp_aux_transfer(struct drm_dp_aux *aux,
					  struct drm_dp_aux_msg *msg)
{
	struct exynos9820_dp_aux *dp =
		container_of(aux, struct exynos9820_dp_aux, dp_aux);
	u8 cmd = msg->request & 0xf;
	bool is_read = (cmd == DP_AUX_CMD_DPCD_READ) ||
		       (cmd == DP_AUX_I2C_READ) ||
		       (cmd == (DP_AUX_I2C_READ | DP_AUX_I2C_MOT));
	int ret;

	if (msg->size > 16)
		return -E2BIG;

	ret = dp_aux_xfer(dp, cmd, msg->address, msg->size,
			  is_read ? NULL : msg->buffer,
			  is_read ? msg->buffer : NULL,
			  msg->size == 0);
	if (ret) {
		msg->reply = is_read ? DP_AUX_NATIVE_REPLY_NACK :
				       DP_AUX_I2C_REPLY_NACK;
		return ret;
	}

	msg->reply = (cmd & 0x8) ? DP_AUX_NATIVE_REPLY_ACK :
				   DP_AUX_I2C_REPLY_ACK;
	return msg->size;
}

static void dp_audio_stop_all(struct exynos9820_dp_aux *dp);

static void dp_drm_stop_hw(struct exynos9820_dp_aux *dp)
{
	u32 val;
	int i;

	dp_audio_stop_all(dp);
	writel(0, dp->link + 0x5404); /* SST1_VIDEO_ENABLE */
	if (dp->decon2) {
		writel(0, dp->decon2 + 0x0000);
		writel(BIT(31), dp->decon2 + 0x0060);
		for (i = 0; i < 300; i++) {
			if (!(readl(dp->decon2 + 0x0000) & BIT(4)))
				break;
			udelay(100);
		}
	}
	val = readl(dp->link + 0x001c);
	writel(val & ~BIT(4), dp->link + 0x001c); /* drop LH_PWR_ON */
	udelay(50);
	dp->drm_active = false;
}

static void dp_drm_update_plane_hw(struct exynos9820_dp_aux *dp,
				   dma_addr_t fb_dma, u32 stride_px,
				   u32 w, u32 h, u32 fourcc, bool shadow)
{
	void __iomem *idma = dp->dma_base + 0x2000;
	u32 idma_fmt = (fourcc == DRM_FORMAT_ARGB8888) ? 0u : 4u;

	writel(0x02000000u | (idma_fmt << 11), idma + 0x0008);
	writel((h << 16) | stride_px, idma + 0x0010);
	writel(0, idma + 0x0014);
	writel((h << 16) | w, idma + 0x0018);
	writel(lower_32_bits(fb_dma), idma + 0x0040);
	writel((h << 16) | w, dp->dpp_gf1 + 0x0018);
	if (shadow)
		writel(BIT(31) | BIT(0), dp->decon2 + 0x0060);
}

static void dp_drm_enable_hw(struct exynos9820_dp_aux *dp,
			     const struct drm_display_mode *mode,
			     dma_addr_t fb_dma, u32 stride_px, u32 fourcc)
{
	void __iomem *idma = dp->dma_base + 0x2000;
	u32 w = mode->hdisplay;
	u32 h = mode->vdisplay;
	u32 htotal = mode->htotal;
	u32 vtotal = mode->vtotal;
	u32 hfp = mode->hsync_start - mode->hdisplay;
	u32 hbp = mode->htotal - mode->hsync_end;
	u32 vfp = mode->vsync_start - mode->vdisplay;
	u32 vbp = mode->vtotal - mode->vsync_end;
	u32 pclk = mode->clock ? mode->clock : 148500;
	u32 lanes = dp->lanes ? dp->lanes : 4;
	u32 bw_code = dp->bw_code ? dp->bw_code : 0x0a;
	u32 link_khz = (bw_code == 0x14) ? 540000 :
		       (bw_code == 0x0a) ? 270000 : 162000;
	u64 tu_num, tu_den, tu_rem;
	u32 tu_int, tu_frac, tu_thr;
	u32 val, vic;
	u8 pwr = 0x01;
	int i;

	if (!dp->decon0 || !dp->decon2 || !dp->dma_base || !dp->dpp_gf1)
		return;

	/* Stop DECON2/SST1 cleanly BEFORE resetting the combo PHY */
	dp_drm_stop_hw(dp);

	/* Cap lane count / link rate to sink DPCD capabilities and try lowest sufficient rate first */
	{
		static const u32 bw_candidates[] = { 0x06, 0x0a, 0x14 };
		u8 cap[2] = {};
		u32 max_bw = 0x14;
		u64 need_kbps = (u64)pclk * 24ULL;
		u32 chosen_bw = bw_code;
		bool trained = false;
		int c;

		if (!dp_aux_xfer(dp, DP_AUX_CMD_DPCD_READ, 0x00001, 2,
				 NULL, cap, false)) {
			u32 max_lanes = cap[1] & 0x1f;

			if (max_lanes == 1 || max_lanes == 2 || max_lanes == 4)
				lanes = min(lanes, max_lanes);
			if (cap[0] >= 0x06 && cap[0] <= 0x14)
				max_bw = cap[0];
			dev_info(dp->dev, "DP DRM sink cap: max_bw=0x%02x max_lanes=%u\n",
				 cap[0], max_lanes);
		}

		for (c = 0; c < ARRAY_SIZE(bw_candidates); c++) {
			u32 cand = bw_candidates[c];
			u32 cand_khz = (cand == 0x14) ? 540000 :
				       (cand == 0x0a) ? 270000 : 162000;
			u64 cap_kbps = (u64)cand_khz * 8ULL * lanes; /* 8b/10b */

			if (cand > max_bw || cap_kbps < need_kbps)
				continue;

			chosen_bw = cand;
			if (!dp_train_link(dp, dp->sbu_sel, lanes, cand)) {
				trained = true;
				break;
			}
		}
		if (!trained)
			dev_warn(dp->dev, "DP DRM training did not lock (using bw=0x%02x lanes=%u)\n",
				 chosen_bw, lanes);
		bw_code = chosen_bw;
	}
	link_khz = (bw_code == 0x14) ? 540000 :
		   (bw_code == 0x0a) ? 270000 : 162000;

	dp_aux_xfer(dp, DP_AUX_CMD_DPCD_WRITE, 0x00600, 1, &pwr, NULL, false);

	/* Reset & init IDMA_GF1 (0x19072000) + DPP_GF1 (0x19022000) */
	writel((readl(idma + 0x0004) & ~(0x3fbu << 1)) | (0x3fbu << 16), idma + 0x0004);
	writel((readl(dp->dpp_gf1 + 0x0004) & ~(0x21u << 1)) | (0x21u << 16),
	       dp->dpp_gf1 + 0x0004);
	writel(readl(idma + 0x0000) | BIT(24), idma + 0x0000);
	writel(readl(dp->dpp_gf1 + 0x0000) | BIT(24), dp->dpp_gf1 + 0x0000);
	for (i = 0; i < 5000; i++) {
		if (!(readl(idma + 0x0000) & BIT(24)) &&
		    !(readl(dp->dpp_gf1 + 0x0000) & BIT(24)))
			break;
		udelay(10);
	}
	writel(BIT(0), idma + 0x0004);
	writel(readl(idma + 0x0000) & ~BIT(9), idma + 0x0000);
	writel(0x44444444, dp->dma_base + 0x0070);
	writel(0x44444444, dp->dma_base + 0x0074);
	writel(0, idma + 0x0058);
	writel(0xffu << 24, idma + 0x000c);

	writel(BIT(0), dp->dpp_gf1 + 0x0004);
	writel(readl(dp->dpp_gf1 + 0x0000) & ~(0x7u << 8), dp->dpp_gf1 + 0x0000);
	writel(0, dp->dpp_gf1 + 0x0a54);
	writel(0, dp->dpp_gf1 + 0x0d00);
	writel(0, dp->dpp_gf1 + 0x0008);

	dp_drm_update_plane_hw(dp, fb_dma, stride_px, w, h, fourcc, false);

	/* Route DECON2 -> DP0 */
	val = readl(dp->decon0 + 0x0270);
	writel((val & ~0x7u) | 2u, dp->decon0 + 0x0270);
	writel(readl(dp->decon0 + 0x00f0) | BIT(28), dp->decon0 + 0x00f0);

	writel(0, dp->decon2 + 0x00f0);
	writel(0x01110000, dp->decon2 + 0x0030);
	writel(BIT(0), dp->decon2 + 0x0070);
	writel(BIT(13) | BIT(12) | BIT(4) | BIT(0), dp->decon2 + 0x0040);
	writel(~0u, dp->decon2 + 0x004c);
	writel(~0u, dp->decon2 + 0x0050);

	writel(0, dp->decon2 + 0x0000);
	writel(0x008, dp->decon2 + 0x0230);
	writel((h << 16) | w, dp->decon2 + 0x00a0);
	writel((h << 16) | w, dp->decon2 + 0x0120);
	writel(0x5, dp->decon2 + 0x012c);
	writel(0, dp->decon2 + 0x0130);
	writel((h << 16) | w, dp->decon2 + 0x0200);
	writel(0xffu << 16, dp->decon2 + 0x0208);
	writel(0, dp->decon2 + 0x020c);

	/* Shared WIN0 blender regs live in DECON0 (0x19031000); DECON0 uses WIN5 */
	val = readl(dp->decon2 + 0x0218);
	writel((val & ~0x7u) | 2u, dp->decon2 + 0x0218);
	writel((0xffu << 24) | (0xffu << 16) | (1u << 8), dp->decon0 + 0x1000);
	writel(0, dp->decon0 + 0x1008);
	writel(((h - 1) << 16) | (w - 1), dp->decon0 + 0x100c);
	writel(0, dp->decon0 + 0x1018);
	writel(BIT(0), dp->decon2 + 0x0214);
	writel(BIT(0), dp->decon0 + 0x0060);
	writel(BIT(31) | BIT(0), dp->decon2 + 0x0060);

	/* Dynamic SST1 video timings & sync polarity */
	writel((1u << 4) |
	       ((mode->flags & DRM_MODE_FLAG_NVSYNC) ? BIT(1) : 0) |
	       ((mode->flags & DRM_MODE_FLAG_NHSYNC) ? BIT(0) : 0),
	       dp->link + 0x5400);
	writel(htotal, dp->link + 0x5414);
	writel(vtotal, dp->link + 0x5418);
	writel(hfp,    dp->link + 0x541c);
	writel(hbp,    dp->link + 0x5420);
	writel(w,      dp->link + 0x5424);
	writel(vfp,    dp->link + 0x5428);
	writel(vbp,    dp->link + 0x542c);
	writel(h,      dp->link + 0x5430);
	writel(pclk / 2, dp->link + 0x5044);
	writel(link_khz, dp->link + 0x5048);
	writel(pclk,     dp->link + 0x504c);
	writel(link_khz, dp->link + 0x5050);

	val = readl(dp->link + 0x5000);
	val |= BIT(11) | BIT(5);
	val &= ~BIT(6);
	writel(val, dp->link + 0x5000);

	/* Dynamic TU (2 pixels/clk on Exynos9820 SST1: 13.2 for 1080p60 4-lane HBR) */
	tu_num = (u64)pclk * 24ULL * 64ULL;
	tu_den = (u64)link_khz * (u64)lanes * 8ULL * 2ULL;
	tu_int = div64_u64(tu_num, tu_den);
	tu_rem = tu_num - (u64)tu_int * tu_den;
	tu_frac = div64_u64(tu_rem * 1000000000ULL, tu_den);
	tu_thr = (tu_int <= 2) ? 7 : (tu_int <= 5) ? 8 : 9;
	writel(1, dp->link + 0x5104);
	writel(1, dp->link + 0x508c);
	writel(tu_int, dp->link + 0x5080);
	writel(tu_frac, dp->link + 0x5084);
	writel(tu_thr, dp->link + 0x5088);

	writel(0, dp->link + 0x5450);
	writel(1, dp->link + 0x5408);
	writel(0, dp->link + 0x540c);

	/* AVI InfoFrame (VIC=16 for 1080p60, else 0) */
	vic = (w == 1920 && h == 1080 && drm_mode_vrefresh(mode) == 60) ? 16 : 0;
	writel((vic << 24) | (0x08u << 8) | 0x10u, dp->link + 0x5c40);
	writel(0, dp->link + 0x5c44);
	writel(0, dp->link + 0x5c48);
	writel(0, dp->link + 0x5c4c);
	writel(readl(dp->link + 0x5c04) | BIT(2), dp->link + 0x5c04);
	writel(readl(dp->link + 0x5c08) | BIT(2), dp->link + 0x5c08);

	for (i = 0; i < 20000; i++) {
		val = readl(dp->link + 0x001c);
		writel(val | BIT(4), dp->link + 0x001c);
		udelay(1);
		if (readl(dp->link + 0x001c) & BIT(5))
			break;
	}

	writel(BIT(1) | BIT(0), dp->decon2 + 0x0000);
	writel(BIT(31) | BIT(0), dp->decon2 + 0x0060);
	writel(1, dp->link + 0x5404);
	dp->drm_active = true;

	dev_info(dp->dev, "DP DRM enabled %ux%u@%d pclk=%u tu=%u.%09u lanes=%u bw=0x%02x dma=%pad\n",
		 w, h, drm_mode_vrefresh(mode), pclk, tu_int, tu_frac,
		 lanes, bw_code, &fb_dma);
}

static const u32 exynos9820_dp_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
};

static int exynos9820_dp_plane_atomic_check(struct drm_plane *plane,
					    struct drm_atomic_state *state)
{
	struct drm_plane_state *new_plane_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;

	if (!new_plane_state->crtc)
		return 0;

	crtc_state = drm_atomic_get_crtc_state(state, new_plane_state->crtc);
	if (IS_ERR(crtc_state))
		return PTR_ERR(crtc_state);

	return drm_atomic_helper_check_plane_state(new_plane_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING,
						   false, true);
}

static void exynos9820_dp_plane_atomic_update(struct drm_plane *plane,
					      struct drm_atomic_state *state)
{
	struct exynos9820_dp_aux *dp =
		container_of(plane, struct exynos9820_dp_aux, primary);
	struct drm_plane_state *pstate = plane->state;
	struct drm_framebuffer *fb = pstate->fb;
	dma_addr_t fb_dma;
	u32 stride_px;

	if (!fb || !dp->drm_active)
		return;

	fb_dma = drm_fb_dma_get_gem_addr(fb, pstate, 0);
	stride_px = fb->pitches[0] / fb->format->cpp[0];
	dp_drm_update_plane_hw(dp, fb_dma, stride_px,
			       min_t(u32, fb->width, pstate->crtc_w),
			       min_t(u32, fb->height, pstate->crtc_h),
			       fb->format->format, true);
}

static const struct drm_plane_helper_funcs exynos9820_dp_plane_helper_funcs = {
	.atomic_check = exynos9820_dp_plane_atomic_check,
	.atomic_update = exynos9820_dp_plane_atomic_update,
};

static const struct drm_plane_funcs exynos9820_dp_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

static void exynos9820_dp_crtc_atomic_enable(struct drm_crtc *crtc,
					     struct drm_atomic_state *state)
{
	struct exynos9820_dp_aux *dp =
		container_of(crtc, struct exynos9820_dp_aux, crtc);
	struct drm_plane_state *pstate = dp->primary.state;
	struct drm_framebuffer *fb = pstate ? pstate->fb : NULL;
	dma_addr_t fb_dma = 0;
	u32 stride_px = crtc->state->adjusted_mode.hdisplay;
	u32 fourcc = DRM_FORMAT_XRGB8888;

	if (!fb) {
		dev_warn(dp->dev, "DP DRM enable without framebuffer\n");
		return;
	}

	fb_dma = drm_fb_dma_get_gem_addr(fb, pstate, 0);
	stride_px = fb->pitches[0] / fb->format->cpp[0];
	fourcc = fb->format->format;

	mutex_lock(&dp->lock);
	dp_drm_enable_hw(dp, &crtc->state->adjusted_mode,
			 fb_dma, stride_px, fourcc);
	mutex_unlock(&dp->lock);
}

static void exynos9820_dp_crtc_atomic_disable(struct drm_crtc *crtc,
					      struct drm_atomic_state *state)
{
	struct exynos9820_dp_aux *dp =
		container_of(crtc, struct exynos9820_dp_aux, crtc);

	mutex_lock(&dp->lock);
	dp_drm_stop_hw(dp);
	mutex_unlock(&dp->lock);

	spin_lock_irq(&crtc->dev->event_lock);
	if (crtc->state->event) {
		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		crtc->state->event = NULL;
	}
	spin_unlock_irq(&crtc->dev->event_lock);
}

static void exynos9820_dp_crtc_atomic_flush(struct drm_crtc *crtc,
					    struct drm_atomic_state *state)
{
	spin_lock_irq(&crtc->dev->event_lock);
	if (crtc->state->event) {
		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		crtc->state->event = NULL;
	}
	spin_unlock_irq(&crtc->dev->event_lock);
}

static const struct drm_crtc_helper_funcs exynos9820_dp_crtc_helper_funcs = {
	.atomic_flush = exynos9820_dp_crtc_atomic_flush,
	.atomic_enable = exynos9820_dp_crtc_atomic_enable,
	.atomic_disable = exynos9820_dp_crtc_atomic_disable,
};

static const struct drm_crtc_funcs exynos9820_dp_crtc_funcs = {
	.reset = drm_atomic_helper_crtc_reset,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
};

static enum drm_connector_status
exynos9820_dp_connector_detect(struct drm_connector *connector, bool force)
{
	struct exynos9820_dp_aux *dp =
		container_of(connector, struct exynos9820_dp_aux, connector);

	if (dp->hpd_connected)
		return connector_status_connected;

	return connector_status_disconnected;
}

static int exynos9820_dp_connector_get_modes(struct drm_connector *connector)
{
	struct exynos9820_dp_aux *dp =
		container_of(connector, struct exynos9820_dp_aux, connector);
	const struct drm_edid *drm_edid;
	int num = 0;

	if (dp->hpd_connected) {
		drm_edid = drm_edid_read_ddc(connector, &dp->dp_aux.ddc);
		if (drm_edid) {
			drm_edid_connector_update(connector, drm_edid);
			num = drm_edid_connector_add_modes(connector);
			drm_edid_free(drm_edid);
		}
	}

	if (num <= 0) {
		num = drm_add_modes_noedid(connector, 1920, 1080);
		drm_set_preferred_mode(connector, 1920, 1080);
	}
	return num;
}

static const struct drm_connector_helper_funcs
exynos9820_dp_connector_helper_funcs = {
	.get_modes = exynos9820_dp_connector_get_modes,
};

static const struct drm_connector_funcs exynos9820_dp_connector_funcs = {
	.detect = exynos9820_dp_connector_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs exynos9820_dp_mode_config_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

DEFINE_DRM_GEM_DMA_FOPS(exynos9820_dp_drm_fops);

static const struct drm_driver exynos9820_dp_drm_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.fops = &exynos9820_dp_drm_fops,
	DRM_GEM_DMA_DRIVER_OPS,
	DRM_FBDEV_DMA_DRIVER_OPS,
	.name = "exynos9820-dp",
	.desc = "Exynos9820 DECON2 DisplayPort DRM",
	.major = 1,
	.minor = 0,
};

static const u32 dp_audio_async_m[3][7] = {
	/* 32k,   44.1k, 48k,   88.2k, 96k,   176.4k, 192k */
	{ 3314,  4567,  4971,  9134,  9942,  18269,  19884 }, /* RBR  1.62G */
	{ 1988,  2740,  2983,  5481,  5965,  10961,  11930 }, /* HBR  2.70G */
	{  994,  1370,  1491,  2740,  2983,   5481,   5965 }, /* HBR2 5.40G */
};

static const u32 dp_audio_m_master[7] = {
	32000, 44100, 48000, 88200, 96000, 176400, 192000
};

static const u32 dp_audio_n_master[3] = {
	81000000, 135000000, 270000000
};

static const u32 dp_audio_iec_fs[7] = {
	0x03, 0x00, 0x02, 0x08, 0x0a, 0x0c, 0x0e
};

static int dp_audio_rate_to_idx(u32 rate)
{
	switch (rate) {
	case 32000:  return 0;
	case 44100:  return 1;
	case 48000:  return 2;
	case 88200:  return 3;
	case 96000:  return 4;
	case 176400: return 5;
	case 192000: return 6;
	default:     return -EINVAL;
	}
}

static unsigned int dp_audio_bw_to_idx(u32 bw_code)
{
	if (bw_code == 0x06)
		return 0;
	if (bw_code == 0x0a)
		return 1;
	return 2;
}

static void dp_audio_set_infoframe(struct exynos9820_dp_aux *dp,
				   u32 channels, bool enable)
{
	u32 ca = (channels == 8) ? 0x13 : (channels == 6) ? 0x0b : 0x00;
	u32 val;

	writel((ca << 24) | ((channels - 1) & 0x7),
	       dp->link + DP_SST1_INFOFRAME_AUDIO_DATA0);
	writel(0, dp->link + DP_SST1_INFOFRAME_AUDIO_DATA1);
	writel(0, dp->link + DP_SST1_INFOFRAME_AUDIO_DATA2);

	val = readl(dp->link + DP_SST1_INFOFRAME_UPDATE);
	if (enable)
		val |= DP_SST1_AUDIO_INFO_BIT;
	else
		val &= ~DP_SST1_AUDIO_INFO_BIT;
	writel(val, dp->link + DP_SST1_INFOFRAME_UPDATE);

	val = readl(dp->link + DP_SST1_INFOFRAME_SEND);
	if (enable)
		val |= DP_SST1_AUDIO_INFO_BIT;
	else
		val &= ~DP_SST1_AUDIO_INFO_BIT;
	writel(val, dp->link + DP_SST1_INFOFRAME_SEND);
}

static void dp_audio_set_ch_status(struct exynos9820_dp_aux *dp,
				   u32 channels, int fs_idx, u32 bit_code)
{
	u32 set0, set1;

	/* CLK_ACCUR=3 (NOT_MATCH), FS_FREQ, CH_NUM, SOURCE_NUM */
	set0 = (3u << 28) | (dp_audio_iec_fs[fs_idx] << 24) |
	       ((channels & 0xf) << 20) | ((channels & 0xf) << 16);
	if (bit_code == 2)      /* 24-bit */
		set1 = (0x5u << 1) | 1u;
	else if (bit_code == 1) /* 20-bit */
		set1 = (0x5u << 1) | 0u;
	else                    /* 16-bit */
		set1 = (0x1u << 1) | 0u;

	writel(set0, dp->link + DP_SST1_AUDIO_BIST_CH_STATUS0);
	writel(set0, dp->link + DP_SST1_AUDIO_CH_1_2_STATUS0);
	writel(set1, dp->link + DP_SST1_AUDIO_BIST_CH_STATUS1);
	writel(set1, dp->link + DP_SST1_AUDIO_CH_1_2_STATUS1);
}

static void dp_audio_hw_stop(struct exynos9820_dp_aux *dp)
{
	u32 val;

	writel(0, dp->link + DP_SST1_AUDIO_BIST_CONTROL);
	writel(0, dp->link + DP_SST1_AUDIO_MASTER_TIMING_GEN);

	val = readl(dp->link + DP_SST1_AUDIO_CONTROL);
	val &= ~BIT(30); /* DMA_REQ_GEN_EN = 0 */
	writel(val, dp->link + DP_SST1_AUDIO_CONTROL);

	udelay(200);
	writel(0, dp->link + DP_SST1_AUDIO_ENABLE);

	val = readl(dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);
	val &= ~DP_SST1_AUDIO_FIFO_FUNC_EN;
	writel(val, dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);

	val = readl(dp->link + DP_SST1_MAIN_FIFO_CONTROL);
	writel(val | DP_SST1_CLEAR_AUDIO_FIFO,
	       dp->link + DP_SST1_MAIN_FIFO_CONTROL);

	dp_audio_set_infoframe(dp, 2, false);
	dp->aud_bist_on = false;
}

static int dp_audio_hw_config(struct exynos9820_dp_aux *dp, u32 rate,
			      u32 channels, u32 bit_code, u32 packed_mode,
			      u32 burst_len, u32 bist_ampl)
{
	int fs_idx = dp_audio_rate_to_idx(rate);
	unsigned int bw_idx = dp_audio_bw_to_idx(dp->bw_code);
	u32 val;

	if (fs_idx < 0 || channels < 2 || channels > 8)
		return -EINVAL;

	dp_audio_hw_stop(dp);

	/* 1. ASYNC MAUD/NAUD for current DP link rate and sample rate */
	val = readl(dp->link + DP_SST1_MAIN_CONTROL);
	val &= ~DP_SST1_MAUD_MODE;
	writel(val, dp->link + DP_SST1_MAIN_CONTROL);
	writel(dp_audio_async_m[bw_idx][fs_idx],
	       dp->link + DP_SST1_MAUD_SFR_CONFIGURE);
	writel(32768, dp->link + DP_SST1_NAUD_SFR_CONFIGURE);

	/* 2. Enable SST1 audio block */
	val = readl(dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);
	val |= DP_SST1_AUDIO_FUNC_EN;
	writel(val, dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);

	/* 3. Audio format & packing (DMA_REQ_GEN_EN=0 for CPU FIFO feed) */
	val = readl(dp->link + DP_SST1_AUDIO_CONTROL);
	val &= ~(BIT(30) | GENMASK(20, 18) | GENMASK(17, 16) | GENMASK(14, 13));
	val |= (((burst_len ? burst_len - 1 : 0) & 0x7u) << 18) |
	       ((packed_mode & 0x3u) << 16) |
	       ((bit_code & 0x3u) << 13) |
	       BIT(5); /* AUDIO_CH_STATUS_SAME */
	writel(val, dp->link + DP_SST1_AUDIO_CONTROL);

	/* 4. Channel count & FIFO enable */
	val = readl(dp->link + DP_SST1_AUDIO_BUFFER_CONTROL);
	val = (val & ~GENMASK(16, 12)) | (((channels - 1) & 0x1fu) << 12);
	writel(val, dp->link + DP_SST1_AUDIO_BUFFER_CONTROL);

	val = readl(dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);
	val |= DP_SST1_AUDIO_FIFO_FUNC_EN;
	writel(val, dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE);

	/* 5. Master timing clocks & FL/FR/C/SW/RL/RR remap */
	writel(dp_audio_m_master[fs_idx], dp->link + DP_SST1_MAUD_MASTER_MODE);
	writel(dp_audio_n_master[bw_idx], dp->link + DP_SST1_NAUD_MASTER_MODE);
	writel(0x03040201, dp->link + DP_SST1_AUDIO_CH_1_4_REMAP);
	writel(0x08070605, dp->link + DP_SST1_AUDIO_CH_5_8_REMAP);

	/* 6. Enable audio + IEC958 channel status */
	writel(1, dp->link + DP_SST1_AUDIO_ENABLE);
	dp_audio_set_ch_status(dp, channels, fs_idx, bit_code);

	if (bist_ampl) {
		writel(((bist_ampl & 0xfu) << 4) | BIT(0),
		       dp->link + DP_SST1_AUDIO_BIST_CONTROL);
		writel(1, dp->link + DP_SST1_AUDIO_MASTER_TIMING_GEN);
		dp->aud_bist_on = true;
	}

	dp_audio_set_infoframe(dp, channels, true);
	return 0;
}

static bool dp_audio_feed_fifo_locked(struct exynos9820_dp_aux *dp)
{
	struct snd_pcm_substream *substream = dp->aud_substream;
	struct snd_pcm_runtime *runtime;
	u32 lvl, target = 44, to_write, i;
	bool elapsed = false;

	if (!substream || !substream->runtime || !substream->runtime->dma_area)
		return false;

	runtime = substream->runtime;
	lvl = (readl(dp->link + DP_SST1_AUDIO_BUFFER_CONTROL) >> 5) & 0x7fu;
	if (lvl == 0 && dp->aud_words_written > 0)
		dp->aud_underruns++;

	if (lvl >= target)
		return false;

	to_write = min_t(u32, target - lvl, 48u);
	for (i = 0; i < to_write; i++) {
		u32 word = *(const u32 *)(runtime->dma_area + dp->aud_pos);

		writel(word, dp->link + DP_SST1_AUDIO_DATA_WRITE_FIFO);
		dp->aud_pos += 4;
		if (dp->aud_pos >= dp->aud_buf_bytes)
			dp->aud_pos = 0;
		dp->aud_period_acc += 4;
		dp->aud_words_written++;
		if (dp->aud_period_acc >= dp->aud_period_bytes) {
			dp->aud_period_acc -= dp->aud_period_bytes;
			elapsed = true;
		}
	}
	return elapsed;
}

static enum hrtimer_restart dp_audio_hrtimer_cb(struct hrtimer *t)
{
	struct exynos9820_dp_aux *dp =
		container_of(t, struct exynos9820_dp_aux, aud_timer);
	struct snd_pcm_substream *substream = NULL;
	unsigned long flags;
	bool elapsed = false;
	bool running;

	spin_lock_irqsave(&dp->aud_lock, flags);
	running = dp->aud_running;
	if (running) {
		substream = dp->aud_substream;
		elapsed = dp_audio_feed_fifo_locked(dp);
	}
	spin_unlock_irqrestore(&dp->aud_lock, flags);

	if (elapsed && substream)
		snd_pcm_period_elapsed(substream);

	spin_lock_irqsave(&dp->aud_lock, flags);
	running = dp->aud_running;
	spin_unlock_irqrestore(&dp->aud_lock, flags);

	if (!running)
		return HRTIMER_NORESTART;

	hrtimer_forward_now(t, dp->aud_tick_ns);
	return HRTIMER_RESTART;
}

static void dp_audio_stop_all(struct exynos9820_dp_aux *dp)
{
	unsigned long flags;

	spin_lock_irqsave(&dp->aud_lock, flags);
	dp->aud_running = false;
	spin_unlock_irqrestore(&dp->aud_lock, flags);
	hrtimer_cancel(&dp->aud_timer);
	dp_audio_hw_stop(dp);
}

static const struct snd_pcm_hardware exynos9820_dp_pcm_hw = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_MMAP |
		SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE,
	.rates = SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 |
		 SNDRV_PCM_RATE_48000 | SNDRV_PCM_RATE_88200 |
		 SNDRV_PCM_RATE_96000 | SNDRV_PCM_RATE_176400 |
		 SNDRV_PCM_RATE_192000,
	.rate_min = 32000,
	.rate_max = 192000,
	.channels_min = 2,
	.channels_max = 8,
	.buffer_bytes_max = 256 * 1024,
	.period_bytes_min = 256,
	.period_bytes_max = 64 * 1024,
	.periods_min = 2,
	.periods_max = 64,
};

static int dp_pcm_open(struct snd_pcm_substream *substream)
{
	struct exynos9820_dp_aux *dp = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	int ret;

	runtime->hw = exynos9820_dp_pcm_hw;
	ret = snd_pcm_hw_constraint_step(runtime, 0,
					 SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 4);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_step(runtime, 0,
					 SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 4);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_step(runtime, 0,
					 SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;

	dp->aud_substream = substream;
	return 0;
}

static int dp_pcm_close(struct snd_pcm_substream *substream)
{
	struct exynos9820_dp_aux *dp = snd_pcm_substream_chip(substream);

	dp_audio_stop_all(dp);
	dp->aud_substream = NULL;
	return 0;
}

static int dp_pcm_hw_params(struct snd_pcm_substream *substream,
			    struct snd_pcm_hw_params *params)
{
	struct exynos9820_dp_aux *dp = snd_pcm_substream_chip(substream);
	unsigned int phys_bits = snd_pcm_format_physical_width(params_format(params));
	unsigned int width = snd_pcm_format_width(params_format(params));
	unsigned int channels = params_channels(params);
	unsigned int rate = params_rate(params);
	u64 words_per_sec, tick_ns;

	if (dp_audio_rate_to_idx(rate) < 0)
		return -EINVAL;

	dp->aud_rate = rate;
	dp->aud_channels = channels;
	dp->aud_bit_code = (width == 24) ? 2 : (width == 20) ? 1 : 0;
	dp->aud_packed_mode = (phys_bits == 32) ? 0 : 2; /* NORMAL vs PACKED_MODE2 */
	dp->aud_burst_len = max_t(u32, (phys_bits * channels) / 32, 1);

	words_per_sec = ((u64)rate * channels * phys_bits) / 32ULL;
	tick_ns = clamp_t(u64, div64_u64(16ULL * NSEC_PER_SEC, words_per_sec),
			  80000ULL, 400000ULL);
	dp->aud_tick_ns = ns_to_ktime(tick_ns);
	return 0;
}

static int dp_pcm_hw_free(struct snd_pcm_substream *substream)
{
	struct exynos9820_dp_aux *dp = snd_pcm_substream_chip(substream);

	dp_audio_stop_all(dp);
	return 0;
}

static int dp_pcm_prepare(struct snd_pcm_substream *substream)
{
	struct exynos9820_dp_aux *dp = snd_pcm_substream_chip(substream);
	unsigned long flags;
	int ret;

	if (!dp->drm_active) {
		dev_warn(dp->dev, "DP audio prepare while DP video is inactive\n");
		return -ENODEV;
	}

	dp_audio_stop_all(dp);

	spin_lock_irqsave(&dp->aud_lock, flags);
	dp->aud_buf_bytes = snd_pcm_lib_buffer_bytes(substream);
	dp->aud_period_bytes = snd_pcm_lib_period_bytes(substream);
	dp->aud_pos = 0;
	dp->aud_period_acc = 0;
	dp->aud_words_written = 0;
	dp->aud_underruns = 0;
	spin_unlock_irqrestore(&dp->aud_lock, flags);

	ret = dp_audio_hw_config(dp, dp->aud_rate, dp->aud_channels,
				 dp->aud_bit_code, dp->aud_packed_mode,
				 dp->aud_burst_len, 0);
	if (ret)
		return ret;

	dev_info(dp->dev, "DP audio prepared: %uHz %uch bit=%u pack=%u burst=%u tick=%lldus bw=0x%02x buf_ctrl=0x%08x\n",
		 dp->aud_rate, dp->aud_channels, dp->aud_bit_code,
		 dp->aud_packed_mode, dp->aud_burst_len,
		 ktime_to_us(dp->aud_tick_ns), dp->bw_code,
		 readl(dp->link + DP_SST1_AUDIO_BUFFER_CONTROL));
	return 0;
}

static int dp_pcm_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct exynos9820_dp_aux *dp = snd_pcm_substream_chip(substream);
	unsigned long flags;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		spin_lock_irqsave(&dp->aud_lock, flags);
		dp_audio_feed_fifo_locked(dp);
		writel(1, dp->link + DP_SST1_AUDIO_MASTER_TIMING_GEN);
		dp->aud_running = true;
		spin_unlock_irqrestore(&dp->aud_lock, flags);
		hrtimer_start(&dp->aud_timer, dp->aud_tick_ns,
			      HRTIMER_MODE_REL_SOFT);
		return 0;

	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		spin_lock_irqsave(&dp->aud_lock, flags);
		dp->aud_running = false;
		writel(0, dp->link + DP_SST1_AUDIO_MASTER_TIMING_GEN);
		spin_unlock_irqrestore(&dp->aud_lock, flags);
		hrtimer_try_to_cancel(&dp->aud_timer);
		return 0;

	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t dp_pcm_pointer(struct snd_pcm_substream *substream)
{
	struct exynos9820_dp_aux *dp = snd_pcm_substream_chip(substream);
	unsigned long flags;
	u32 pos;

	spin_lock_irqsave(&dp->aud_lock, flags);
	pos = dp->aud_pos;
	spin_unlock_irqrestore(&dp->aud_lock, flags);

	return bytes_to_frames(substream->runtime, pos);
}

static const struct snd_pcm_ops exynos9820_dp_pcm_ops = {
	.open = dp_pcm_open,
	.close = dp_pcm_close,
	.hw_params = dp_pcm_hw_params,
	.hw_free = dp_pcm_hw_free,
	.prepare = dp_pcm_prepare,
	.trigger = dp_pcm_trigger,
	.pointer = dp_pcm_pointer,
};

static ssize_t audio_bist_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);
	unsigned int ampl = 0;
	int ret;

	if (kstrtouint(buf, 0, &ampl))
		return -EINVAL;

	if (!ampl) {
		dp_audio_stop_all(dp);
		dev_info(dev, "DP audio BIST stopped\n");
		return count;
	}

	if (ampl > 15)
		ampl = 15;

	dp_audio_stop_all(dp);
	ret = dp_audio_hw_config(dp, 48000, 2, 0, 2, 1, ampl);
	if (ret)
		return ret;

	dev_info(dev, "DP audio BIST started (48kHz 2ch ampl=%u bw=0x%02x): func=0x%08x ctl=0x%08x en=0x%08x mtg=0x%08x bist=0x%08x buf=0x%08x maud=%u/%u\n",
		 ampl, dp->bw_code,
		 readl(dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE),
		 readl(dp->link + DP_SST1_AUDIO_CONTROL),
		 readl(dp->link + DP_SST1_AUDIO_ENABLE),
		 readl(dp->link + DP_SST1_AUDIO_MASTER_TIMING_GEN),
		 readl(dp->link + DP_SST1_AUDIO_BIST_CONTROL),
		 readl(dp->link + DP_SST1_AUDIO_BUFFER_CONTROL),
		 readl(dp->link + DP_SST1_MAUD_SFR_CONFIGURE),
		 readl(dp->link + DP_SST1_NAUD_SFR_CONFIGURE));
	return count;
}

static ssize_t audio_bist_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct exynos9820_dp_aux *dp = dev_get_drvdata(dev);
	u32 buf_ctrl = readl(dp->link + DP_SST1_AUDIO_BUFFER_CONTROL);

	return sysfs_emit(buf,
		"bist=%d running=%d words=%llu underruns=%u fifo_lvl=%u\n"
		"func=0x%08x ctl=0x%08x en=0x%08x mtg=0x%08x bist_reg=0x%08x buf=0x%08x\n"
		"maud_sfr=%u/%u maud_mst=%u/%u if_upd=0x%08x if_snd=0x%08x if0=0x%08x\n",
		dp->aud_bist_on, dp->aud_running, dp->aud_words_written,
		dp->aud_underruns, (buf_ctrl >> 5) & 0x7fu,
		readl(dp->link + DP_SYSTEM_SST1_FUNCTION_ENABLE),
		readl(dp->link + DP_SST1_AUDIO_CONTROL),
		readl(dp->link + DP_SST1_AUDIO_ENABLE),
		readl(dp->link + DP_SST1_AUDIO_MASTER_TIMING_GEN),
		readl(dp->link + DP_SST1_AUDIO_BIST_CONTROL),
		buf_ctrl,
		readl(dp->link + DP_SST1_MAUD_SFR_CONFIGURE),
		readl(dp->link + DP_SST1_NAUD_SFR_CONFIGURE),
		readl(dp->link + DP_SST1_MAUD_MASTER_MODE),
		readl(dp->link + DP_SST1_NAUD_MASTER_MODE),
		readl(dp->link + DP_SST1_INFOFRAME_UPDATE),
		readl(dp->link + DP_SST1_INFOFRAME_SEND),
		readl(dp->link + DP_SST1_INFOFRAME_AUDIO_DATA0));
}
static DEVICE_ATTR_RW(audio_bist);

static int exynos9820_dp_audio_register(struct exynos9820_dp_aux *dp)
{
	struct snd_card *card;
	struct snd_pcm *pcm;
	int ret;

	spin_lock_init(&dp->aud_lock);
	hrtimer_setup(&dp->aud_timer, dp_audio_hrtimer_cb,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL_SOFT);

	/* Use card index 1 so beyond-audio remains card 0 (/dev/snd/pcmC0D*p). */
	ret = snd_devm_card_new(dp->dev, 1, "ExynosDP", THIS_MODULE, 0, &card);
	if (ret)
		return ret;

	strscpy(card->driver, "exynos9820-dp", sizeof(card->driver));
	strscpy(card->shortname, "Exynos9820 DP Audio", sizeof(card->shortname));
	strscpy(card->longname, "Samsung Exynos9820 DisplayPort SST1 Audio",
		sizeof(card->longname));

	ret = snd_pcm_new(card, "DP PCM", 0, 1, 0, &pcm);
	if (ret)
		return ret;

	pcm->private_data = dp;
	strscpy(pcm->name, "DisplayPort", sizeof(pcm->name));
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &exynos9820_dp_pcm_ops);
	snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_CONTINUOUS, NULL,
				       64 * 1024, 256 * 1024);

	ret = snd_card_register(card);
	if (ret)
		return ret;

	dp->snd_card = card;
	dp->snd_pcm = pcm;
	dev_info(dp->dev, "Exynos9820 DP Audio registered (card%d, /dev/snd/pcmC%dD0p)\n",
		 card->number, card->number);
	return 0;
}

static int exynos9820_dp_aux_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos9820_dp_aux *dp;
	struct resource *res;
	int ret;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(dev, ret, "failed to set 32-bit DMA mask\n");

	dp = devm_drm_dev_alloc(dev, &exynos9820_dp_drm_driver,
				struct exynos9820_dp_aux, drm);
	if (IS_ERR(dp))
		return PTR_ERR(dp);

	mutex_init(&dp->lock);
	mutex_init(&dp->aux_lock);
	dp->dev = dev;
	dp->lanes = 4;
	dp->bw_code = 0x0a;

	dp->link = devm_platform_ioremap_resource_byname(pdev, "link");
	if (IS_ERR(dp->link))
		return PTR_ERR(dp->link);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "phy");
	if (res)
		dp->phy = devm_ioremap(dev, res->start, resource_size(res));

	dp->decon0 = devm_ioremap(dev, 0x19030000, 0x2000);
	dp->decon2 = devm_ioremap(dev, 0x19050000, 0x2000);
	dp->dma_base = devm_ioremap(dev, 0x19070000, 0x7000);
	dp->dpp_gf1 = devm_ioremap(dev, 0x19022000, 0x1000);

	dp->aux_sw_oe = devm_gpiod_get_optional(dev, "aux-sw-oe", GPIOD_OUT_HIGH);
	if (IS_ERR(dp->aux_sw_oe))
		return dev_err_probe(dev, PTR_ERR(dp->aux_sw_oe), "aux-sw-oe\n");

	dp->sbu_sw_sel = devm_gpiod_get_optional(dev, "sbu-sw-sel", GPIOD_OUT_LOW);
	if (IS_ERR(dp->sbu_sw_sel))
		return dev_err_probe(dev, PTR_ERR(dp->sbu_sw_sel), "sbu-sw-sel\n");

	/* Register drm_dp_aux for standard DPCD + DDC/EDID */
	dp->dp_aux.name = "exynos9820-dp-aux";
	dp->dp_aux.dev = dev;
	dp->dp_aux.drm_dev = &dp->drm;
	dp->dp_aux.transfer = exynos9820_dp_aux_transfer;
	drm_dp_aux_init(&dp->dp_aux);
	ret = drm_dp_aux_register(&dp->dp_aux);
	if (ret)
		return dev_err_probe(dev, ret, "drm_dp_aux_register\n");

	/* Configure DRM KMS mode pipeline: Primary(GF1) -> CRTC(DECON2) -> Encoder -> DP Connector */
	ret = drmm_mode_config_init(&dp->drm);
	if (ret)
		goto err_aux;

	dp->drm.mode_config.min_width = 640;
	dp->drm.mode_config.min_height = 480;
	dp->drm.mode_config.max_width = 3840;
	dp->drm.mode_config.max_height = 2160;
	dp->drm.mode_config.funcs = &exynos9820_dp_mode_config_funcs;

	ret = drm_universal_plane_init(&dp->drm, &dp->primary, 0,
				       &exynos9820_dp_plane_funcs,
				       exynos9820_dp_formats,
				       ARRAY_SIZE(exynos9820_dp_formats),
				       NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		goto err_aux;
	drm_plane_helper_add(&dp->primary, &exynos9820_dp_plane_helper_funcs);

	ret = drm_crtc_init_with_planes(&dp->drm, &dp->crtc, &dp->primary, NULL,
					&exynos9820_dp_crtc_funcs, "DECON2");
	if (ret)
		goto err_aux;
	drm_crtc_helper_add(&dp->crtc, &exynos9820_dp_crtc_helper_funcs);

	ret = drm_simple_encoder_init(&dp->drm, &dp->encoder,
				      DRM_MODE_ENCODER_TMDS);
	if (ret)
		goto err_aux;
	dp->encoder.possible_crtcs = drm_crtc_mask(&dp->crtc);

	ret = drm_connector_init_with_ddc(&dp->drm, &dp->connector,
					  &exynos9820_dp_connector_funcs,
					  DRM_MODE_CONNECTOR_DisplayPort,
					  &dp->dp_aux.ddc);
	if (ret)
		goto err_aux;
	drm_connector_helper_add(&dp->connector,
				 &exynos9820_dp_connector_helper_funcs);
	dp->connector.polled = DRM_CONNECTOR_POLL_HPD;
	drm_connector_attach_encoder(&dp->connector, &dp->encoder);

	drm_mode_config_reset(&dp->drm);

	ret = drm_dev_register(&dp->drm, 0);
	if (ret)
		goto err_aux;

	drm_client_setup(&dp->drm, NULL);

	dev_set_drvdata(dev, dp);
	g_dp_aux = dp;
	device_create_file(dev, &dev_attr_regs);
	device_create_file(dev, &dev_attr_edid);
	device_create_file(dev, &dev_attr_probe_aux);
	device_create_file(dev, &dev_attr_train_link);
	device_create_file(dev, &dev_attr_bist_1080p);
	device_create_file(dev, &dev_attr_decon_1080p);
	device_create_file(dev, &dev_attr_decon_fb);
	device_create_file(dev, &dev_attr_dp_diag);
	device_create_file(dev, &dev_attr_drm_hpd);
	device_create_file(dev, &dev_attr_audio_bist);

	ret = exynos9820_dp_audio_register(dp);
	if (ret)
		dev_warn(dev, "DP audio card registration failed: %d\n", ret);

	dev_info(dev, "Exynos9820 DECON2 DisplayPort DRM ready (card%d, oe=%d sel=%d)\n",
		 dp->drm.primary->index, !!dp->aux_sw_oe, !!dp->sbu_sw_sel);
	return 0;

err_aux:
	drm_dp_aux_unregister(&dp->dp_aux);
	return ret;
}

static const struct of_device_id exynos9820_dp_aux_match[] = {
	{ .compatible = "samsung,exynos9820-dp-aux" },
	{ }
};
MODULE_DEVICE_TABLE(of, exynos9820_dp_aux_match);

static struct platform_driver exynos9820_dp_aux_driver = {
	.probe = exynos9820_dp_aux_probe,
	.driver = {
		.name = "exynos9820-dp-aux",
		.of_match_table = exynos9820_dp_aux_match,
	},
};
static int __init exynos9820_dp_aux_init(void)
{
	return platform_driver_register(&exynos9820_dp_aux_driver);
}
late_initcall(exynos9820_dp_aux_init);

MODULE_DESCRIPTION("Exynos9820 DisplayPort AUX/DPCD/EDID bring-up driver");
MODULE_LICENSE("GPL");
