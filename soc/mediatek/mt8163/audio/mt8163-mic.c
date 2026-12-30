// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal MediaTek MT8163 AFE + MT6323 PMIC microphone capture bring-up driver.
 *
 * Exposes debugfs under /sys/kernel/debug/mt8163-mic/:
 *   - regs:    read-only dump of key AFE and MT6323 audio registers
 *   - capture: runs a 0.5 s 16 kHz stereo S16LE VUL capture and prints stats
 *   - pcm:     raw S16LE PCM buffer from the last capture
 */

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>

/* SPM legacy layout (MT8163 / MT8173) */
#define SPM_BASE		0x10006000
#define SPM_AUDIO_PWR_CON	0x029c
#define SPM_PWR_STATUS		0x060c
#define SPM_PWR_STATUS_2ND	0x0610
#define PWR_STATUS_AUDIO	BIT(24)
#define PWR_RST_B		BIT(0)
#define PWR_ISO			BIT(1)
#define PWR_ON			BIT(2)
#define PWR_ON_2ND		BIT(3)
#define PWR_CLK_DIS		BIT(4)
#define AUDIO_SRAM_PDN_BITS	GENMASK(11, 8)
#define AUDIO_SRAM_PDN_ACK_BITS	GENMASK(15, 12)

/* MT8163 AFE registers (base 0x11220000) */
#define AUDIO_TOP_CON0		0x0000
#define AFE_DAC_CON0		0x0010
#define AFE_DAC_CON1		0x0014
#define AFE_VUL_BASE		0x0080
#define AFE_VUL_END		0x0088
#define AFE_VUL_CUR		0x008c
#define AFE_ADDA_UL_SRC_CON0	0x0114
#define AFE_ADDA_UL_SRC_CON1	0x0118
#define AFE_ADDA_TOP_CON0	0x0120
#define AFE_ADDA_UL_DL_CON0	0x0124
#define AFE_ADDA_NEWIF_CFG0	0x0138
#define AFE_ADDA_NEWIF_CFG1	0x013c
#define AFE_CONN3		0x002c
#define AFE_CONN9		0x0468
#define AFE_CONN10		0x046c
#define AFE_AUD_PAD_TOP		0x0e40

/* MT6323 PMIC audio registers (via pwrap regmap) */
#define PMIC_TOP_CKPDN0		0x0102
#define PMIC_TOP_CKPDN0_CLR	0x0106
#define PMIC_TOP_CKPDN1		0x0108
#define PMIC_TOP_CKPDN1_SET	0x010a
#define PMIC_TOP_CKPDN1_CLR	0x010c
#define PMIC_TOP_CKPDN2		0x010e
#define PMIC_TOP_CKPDN2_CLR	0x0112
#define PMIC_AUDTOP_CON0	0x0700
#define PMIC_AUDTOP_CON1	0x0702
#define PMIC_AUDTOP_CON2	0x0704
#define PMIC_AUDTOP_CON3	0x0706
#define PMIC_AUDTOP_CON4	0x0708
#define PMIC_AUDTOP_CON5	0x070a
#define PMIC_AUDTOP_CON6	0x070c
#define PMIC_AUDTOP_CON7	0x070e
#define PMIC_AUDTOP_CON8	0x0710
#define PMIC_AUDTOP_CON9	0x0712
#define PMIC_ABB_AFE_CON0	0x4000
#define PMIC_ABB_AFE_CON1	0x4002
#define PMIC_ABB_AFE_CON2	0x4004
#define PMIC_ABB_AFE_CON5	0x400a
#define PMIC_ABB_AFE_CON6	0x400c
#define PMIC_ABB_AFE_CON8	0x4010
#define PMIC_ABB_AFE_CON9	0x4012
#define PMIC_ABB_AFE_CON10	0x4014
#define PMIC_ABB_AFE_CON11	0x4016
#define PMIC_ABB_AFE_STA0	0x4018
#define PMIC_AFE_PMIC_NEWIF_CFG0 0x4024
#define PMIC_AFE_PMIC_NEWIF_CFG2 0x4028

#define CAP_RATE_HZ		16000
#define CAP_CHANNELS		2
#define CAP_BYTES		(CAP_RATE_HZ * CAP_CHANNELS * 2 / 2) /* 0.5 s = 32000 B */
#define DMA_BUF_SIZE		65536

struct mt8163_mic {
	struct device *dev;
	void __iomem *afe;
	void __iomem *spm;
	struct regmap *pmic;
	struct clk *clk_infra;
	struct clk *clk_audio;
	struct clk *clk_intbus;
	void *dma_cpu;
	dma_addr_t dma_addr;
	u32 last_bytes;
	u32 pmic_addr;
	bool pmic_keep;
	bool spm_powered;
	struct dentry *dbg_dir;
	struct mutex lock;
};

static int mt8163_mic_spm_power_on(struct mt8163_mic *mic)
{
	void __iomem *con = mic->spm + SPM_AUDIO_PWR_CON;
	u32 pre_con, pre_sta, pre_sta2;
	int i;

	pre_con = readl(con);
	pre_sta = readl(mic->spm + SPM_PWR_STATUS);
	pre_sta2 = readl(mic->spm + SPM_PWR_STATUS_2ND);

	writel(pre_con | PWR_ON, con);
	writel(readl(con) | PWR_ON_2ND, con);

	for (i = 0; i < 1000; i++) {
		if ((readl(mic->spm + SPM_PWR_STATUS) & PWR_STATUS_AUDIO) &&
		    (readl(mic->spm + SPM_PWR_STATUS_2ND) & PWR_STATUS_AUDIO))
			break;
		udelay(10);
	}
	if (i == 1000) {
		dev_err(mic->dev,
			"AUDIO MTCMOS timeout: pre=%#x/%#x/%#x cur=%#x/%#x/%#x\n",
			pre_con, pre_sta, pre_sta2,
			readl(con),
			readl(mic->spm + SPM_PWR_STATUS),
			readl(mic->spm + SPM_PWR_STATUS_2ND));
		return -ETIMEDOUT;
	}

	writel(readl(con) & ~PWR_CLK_DIS, con);
	writel(readl(con) & ~PWR_ISO, con);
	writel(readl(con) | PWR_RST_B, con);

	writel(readl(con) & ~AUDIO_SRAM_PDN_BITS, con);
	for (i = 0; i < 1000; i++) {
		if (!(readl(con) & AUDIO_SRAM_PDN_ACK_BITS))
			break;
		udelay(10);
	}
	if (i == 1000)
		dev_warn(mic->dev, "AUDIO SRAM PDN ack timeout: con=%#x\n",
			 readl(con));

	mic->spm_powered = true;
	dev_info(mic->dev,
		 "AUDIO MTCMOS on: pre=%#x/%#x/%#x post=%#x/%#x/%#x\n",
		 pre_con, pre_sta, pre_sta2,
		 readl(con),
		 readl(mic->spm + SPM_PWR_STATUS),
		 readl(mic->spm + SPM_PWR_STATUS_2ND));
	return 0;
}

static struct regmap *mt8163_mic_find_pmic(void)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct mt6397_chip *chip;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6323");
	if (!np)
		return NULL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return NULL;
	chip = platform_get_drvdata(pdev);
	put_device(&pdev->dev);
	return chip ? chip->regmap : NULL;
}

static int mt8163_mic_regs_show(struct seq_file *m, void *unused)
{
	struct mt8163_mic *mic = m->private;
	static const u32 afe_regs[] = {
		AUDIO_TOP_CON0, AFE_DAC_CON0, AFE_DAC_CON1,
		AFE_VUL_BASE, AFE_VUL_END, AFE_VUL_CUR,
		AFE_ADDA_UL_SRC_CON0, AFE_ADDA_UL_SRC_CON1,
		AFE_ADDA_TOP_CON0, AFE_ADDA_UL_DL_CON0,
		AFE_CONN9, AFE_CONN10, AFE_AUD_PAD_TOP,
	};
	int i;

	seq_puts(m, "=== SPM ===\n");
	seq_printf(m, "pwr_con: 0x%08x sta: 0x%08x sta2: 0x%08x powered=%d\n",
		   readl(mic->spm + SPM_AUDIO_PWR_CON),
		   readl(mic->spm + SPM_PWR_STATUS),
		   readl(mic->spm + SPM_PWR_STATUS_2ND),
		   mic->spm_powered);
	if (!mic->spm_powered)
		return 0;

	seq_puts(m, "=== AFE ===\n");
	for (i = 0; i < ARRAY_SIZE(afe_regs); i++)
		seq_printf(m, "0x%04x: 0x%08x\n", afe_regs[i],
			   readl(mic->afe + afe_regs[i]));

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt8163_mic_regs);

static int mt8163_mic_pmic_regs_show(struct seq_file *m, void *unused)
{
	struct mt8163_mic *mic = m->private;
	static const u32 pmic_regs[] = {
		PMIC_TOP_CKPDN0, PMIC_TOP_CKPDN2,
		PMIC_AUDTOP_CON0, PMIC_AUDTOP_CON1, PMIC_AUDTOP_CON2,
		PMIC_AUDTOP_CON3, PMIC_AUDTOP_CON4, PMIC_AUDTOP_CON5,
		PMIC_AUDTOP_CON6, PMIC_AUDTOP_CON7, PMIC_AUDTOP_CON8,
		PMIC_AUDTOP_CON9,
	};
	int i;

	if (!mic->pmic)
		mic->pmic = mt8163_mic_find_pmic();
	if (!mic->pmic) {
		seq_puts(m, "pmic not found\n");
		return 0;
	}
	seq_puts(m, "=== MT6323 ===\n");
	for (i = 0; i < ARRAY_SIZE(pmic_regs); i++) {
		unsigned int v = 0;
		int r = regmap_read(mic->pmic, pmic_regs[i], &v);

		if (r)
			seq_printf(m, "0x%04x: err=%d\n", pmic_regs[i], r);
		else
			seq_printf(m, "0x%04x: 0x%04x\n", pmic_regs[i], v);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt8163_mic_pmic_regs);

static void mt8163_mic_pmic_ul(struct mt8163_mic *mic, bool on)
{
	struct regmap *pmic = mic->pmic;
	unsigned int st = 0;
	int r = 0;

	if (!pmic)
		return;
	if (on) {
		/* Exact MT8163+MT6323 TurnOnADcPowerACC sequence (16 kHz, ADC1) */
		r |= regmap_write(pmic, PMIC_TOP_CKPDN1_CLR, 0x0100);
		r |= regmap_write(pmic, PMIC_AFE_PMIC_NEWIF_CFG2,
				  0x302f | (1 << 10));
		r |= regmap_update_bits(pmic, PMIC_ABB_AFE_CON1, 0x0010, 0x0000);
		/* TopCtlChangeTrigger: toggle bit 8 of ABB_AFE_CON11 */
		regmap_read(pmic, PMIC_ABB_AFE_CON11, &st);
		r |= regmap_update_bits(pmic, PMIC_ABB_AFE_CON11, 0x0100,
					((st & 1) ? 0 : 1) << 8);
		r |= regmap_update_bits(pmic, PMIC_ABB_AFE_CON0, 0x0002, 0x0002);

		/* Power up LCH/RCH 1.4V/2.4V, select ADC1, PGA +12dB, enable ADCs & MICBIAS */
		r |= regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x7f80, 0x7800);
		r |= regmap_update_bits(pmic, PMIC_AUDTOP_CON2, 0x00ff, 0x00f0);
		r |= regmap_update_bits(pmic, PMIC_AUDTOP_CON3, 0x0100, 0x0000);
		r |= regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x000f, 0x0000);
		r |= regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x0070, 0x0030);
		r |= regmap_update_bits(pmic, PMIC_AUDTOP_CON1, 0x0700, 0x0300);
		r |= regmap_update_bits(pmic, PMIC_AUDTOP_CON8, 0x0008, 0x0008);
		r |= regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x0180, 0x0180);
		r |= regmap_update_bits(pmic, PMIC_AUDTOP_CON2, 0x0003, 0x0003);
		usleep_range(2000, 3000);
		if (r)
			dev_warn(mic->dev, "pmic_ul(on) regmap err=%d\n", r);
	} else {
		regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x0180, 0x0000);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON2, 0x0003, 0x0000);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x7f80, 0x6000);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON2, 0x00ff, 0x00c0);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON8, 0x0008, 0x0000);
		regmap_update_bits(pmic, PMIC_ABB_AFE_CON0, 0x0002, 0x0000);
		regmap_write(pmic, PMIC_TOP_CKPDN1_SET, 0x0100);
	}
}

static int mt8163_mic_pmic_afe_show(struct seq_file *m, void *unused)
{
	struct mt8163_mic *mic = m->private;
	unsigned int ckpdn2 = 0, v = 0;
	u32 reg;

	if (!mic->pmic)
		mic->pmic = mt8163_mic_find_pmic();
	if (!mic->pmic) {
		seq_puts(m, "pmic not found\n");
		return 0;
	}
	regmap_write(mic->pmic, PMIC_TOP_CKPDN2_CLR, 0x0003);
	regmap_read(mic->pmic, PMIC_TOP_CKPDN2, &ckpdn2);
	seq_printf(m, "TOP_CKPDN2=0x%04x\n", ckpdn2);
	for (reg = 0x4000; reg <= 0x403e; reg += 2) {
		int r = regmap_read(mic->pmic, reg, &v);

		if (r)
			seq_printf(m, "0x%04x: err=%d\n", reg, r);
		else
			seq_printf(m, "0x%04x: 0x%04x\n", reg, v);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt8163_mic_pmic_afe);

static int mt8163_mic_pmic_val_get(void *data, u64 *val)
{
	struct mt8163_mic *mic = data;
	unsigned int v = 0;
	int r;

	if (!mic->pmic)
		mic->pmic = mt8163_mic_find_pmic();
	if (!mic->pmic)
		return -ENODEV;
	r = regmap_read(mic->pmic, mic->pmic_addr, &v);
	if (r)
		return r;
	*val = v;
	return 0;
}

static int mt8163_mic_pmic_val_set(void *data, u64 val)
{
	struct mt8163_mic *mic = data;

	if (!mic->pmic)
		mic->pmic = mt8163_mic_find_pmic();
	if (!mic->pmic)
		return -ENODEV;
	return regmap_write(mic->pmic, mic->pmic_addr, (unsigned int)val);
}
DEFINE_DEBUGFS_ATTRIBUTE(mt8163_mic_pmic_val_fops,
			 mt8163_mic_pmic_val_get,
			 mt8163_mic_pmic_val_set,
			 "0x%04llx\n");

static int mt8163_mic_capture_show(struct seq_file *m, void *unused)
{
	struct mt8163_mic *mic = m->private;
	const s16 *s = mic->dma_cpu;
	u32 base = (u32)mic->dma_addr;
	u32 cur0, cur1, delta, nsamples, i;
	s64 sum = 0, sum_sq = 0;
	s16 smin = 32767, smax = -32768;
	u32 nonzero = 0, zc = 0;

	mutex_lock(&mic->lock);
	if (!mic->spm_powered) {
		seq_puts(m, "error: AUDIO MTCMOS not powered on\n");
		mutex_unlock(&mic->lock);
		return 0;
	}
	if (!mic->pmic)
		mic->pmic = mt8163_mic_find_pmic();

	memset(mic->dma_cpu, 0, DMA_BUF_SIZE);
	wmb();

	/* Power up MT6323 uplink (unless pmic_keep is set to preserve manual tweaks) */
	if (!mic->pmic_keep)
		mt8163_mic_pmic_ul(mic, true);

	/* Route ADDA_UL (I03/I04) -> VUL (O09/O10); Auddrv_Bus_Init sets bit 14 */
	writel(0x00004000, mic->afe + AUDIO_TOP_CON0);
	writel(BIT(0) | BIT(3), mic->afe + AFE_CONN3);

	/* Configure VUL DMA buffer (stereo, 16 kHz = mode 4 in bits 19:16) */
	writel(base, mic->afe + AFE_VUL_BASE);
	writel(base + DMA_BUF_SIZE - 1, mic->afe + AFE_VUL_END);
	writel((readl(mic->afe + AFE_DAC_CON1) & ~(GENMASK(19, 16) | BIT(27))) |
	       (4 << 16), mic->afe + AFE_DAC_CON1);

	/* Internal ADC, 16 kHz (bits 20:17 = (1<<19)|(1<<17)); preserve tweaks if pmic_keep */
	if (!mic->pmic_keep) {
		writel(readl(mic->afe + AFE_ADDA_TOP_CON0) & ~BIT(0),
		       mic->afe + AFE_ADDA_TOP_CON0);
		writel((1 << 19) | (1 << 17) | BIT(0),
		       mic->afe + AFE_ADDA_UL_SRC_CON0);
		writel(0x03f87201, mic->afe + AFE_ADDA_NEWIF_CFG0);
		writel((readl(mic->afe + AFE_ADDA_NEWIF_CFG1) & ~0x00000c00) |
		       (1 << 10), mic->afe + AFE_ADDA_NEWIF_CFG1);
		writel(readl(mic->afe + AFE_ADDA_UL_DL_CON0) | BIT(0),
		       mic->afe + AFE_ADDA_UL_DL_CON0);
	}

	/* Enable AFE (bit 0) and VUL (bit 3) */
	writel(readl(mic->afe + AFE_DAC_CON0) | BIT(0) | BIT(3),
	       mic->afe + AFE_DAC_CON0);

	cur0 = readl(mic->afe + AFE_VUL_CUR);
	msleep(500);
	cur1 = readl(mic->afe + AFE_VUL_CUR);

	/* Snapshot live PMIC audio registers while clocks are ungated */
	{
		unsigned int v0 = 0, v1 = 0, v4 = 0, v5 = 0, v8 = 0;
		unsigned int u0 = 0, uh = 0, ul = 0, c2 = 0, t2 = 0;

		if (mic->pmic) {
			regmap_read(mic->pmic, PMIC_TOP_CKPDN2, &t2);
			regmap_read(mic->pmic, PMIC_AUDTOP_CON0, &v0);
			regmap_read(mic->pmic, PMIC_AUDTOP_CON1, &v1);
			regmap_read(mic->pmic, PMIC_AUDTOP_CON4, &v4);
			regmap_read(mic->pmic, PMIC_AUDTOP_CON5, &v5);
			regmap_read(mic->pmic, PMIC_AUDTOP_CON8, &v8);
			regmap_read(mic->pmic, PMIC_ABB_AFE_CON0, &u0);
			regmap_read(mic->pmic, PMIC_ABB_AFE_CON5, &uh);
			regmap_read(mic->pmic, PMIC_ABB_AFE_STA0, &ul);
			regmap_read(mic->pmic, PMIC_AFE_PMIC_NEWIF_CFG2, &c2);
		}
		seq_printf(m,
			   "live pmic: ckpdn2=%#x aud0=%#x aud1=%#x aud4=%#x aud5=%#x aud8=%#x ul_dl=%#x ul_h=%#x ul_l=%#x newif2=%#x\n",
			   t2, v0, v1, v4, v5, v8, u0, uh, ul, c2);
		seq_printf(m,
			   "live afe:  dac0=%#x dac1=%#x ul_src0=%#x ul_dl=%#x conn3=%#x conn9=%#x conn10=%#x pad=%#x\n",
			   readl(mic->afe + AFE_DAC_CON0),
			   readl(mic->afe + AFE_DAC_CON1),
			   readl(mic->afe + AFE_ADDA_UL_SRC_CON0),
			   readl(mic->afe + AFE_ADDA_UL_DL_CON0),
			   readl(mic->afe + AFE_CONN3),
			   readl(mic->afe + AFE_CONN9),
			   readl(mic->afe + AFE_CONN10),
			   readl(mic->afe + AFE_AUD_PAD_TOP));
	}

	/* Stop capture */
	writel(readl(mic->afe + AFE_DAC_CON0) & ~BIT(3),
	       mic->afe + AFE_DAC_CON0);
	if (!mic->pmic_keep) {
		writel(0x30, mic->afe + AFE_AUD_PAD_TOP);
		writel(readl(mic->afe + AFE_ADDA_UL_SRC_CON0) & ~BIT(0),
		       mic->afe + AFE_ADDA_UL_SRC_CON0);
		usleep_range(150, 300);
		writel(readl(mic->afe + AFE_ADDA_UL_DL_CON0) & ~BIT(0),
		       mic->afe + AFE_ADDA_UL_DL_CON0);
		mt8163_mic_pmic_ul(mic, false);
	}

	rmb();
	delta = cur1 >= cur0 ? cur1 - cur0 : 0;
	mic->last_bytes = min_t(u32, delta ? delta : CAP_BYTES, DMA_BUF_SIZE);
	nsamples = mic->last_bytes / 2;

	for (i = 0; i < nsamples; i++) {
		s16 v = s[i];

		if (v)
			nonzero++;
		if (v < smin)
			smin = v;
		if (v > smax)
			smax = v;
		sum += v;
		sum_sq += (s64)v * (s64)v;
		if (i > 0 && ((s[i - 1] < 0 && v >= 0) ||
			      (s[i - 1] >= 0 && v < 0)))
			zc++;
	}

	seq_printf(m, "dma_base=0x%08x cur0=0x%08x cur1=0x%08x delta=%u bytes\n",
		   base, cur0, cur1, delta);
	seq_printf(m, "samples=%u nonzero=%u min=%d max=%d mean=%lld rms_sq=%lld zc=%u\n",
		   nsamples, nonzero, smin, smax,
		   nsamples ? div_s64(sum, nsamples) : 0,
		   nsamples ? div_s64(sum_sq, nsamples) : 0,
		   zc);
	seq_puts(m, "first16:");
	for (i = 0; i < min_t(u32, 16, nsamples); i++)
		seq_printf(m, " %d", s[i]);
	seq_putc(m, '\n');

	mutex_unlock(&mic->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt8163_mic_capture);

static ssize_t mt8163_mic_pcm_read(struct file *filp, char __user *buf,
				   size_t count, loff_t *ppos)
{
	struct mt8163_mic *mic = filp->private_data;

	return simple_read_from_buffer(buf, count, ppos, mic->dma_cpu,
				       mic->last_bytes);
}

static const struct file_operations mt8163_mic_pcm_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = mt8163_mic_pcm_read,
	.llseek = default_llseek,
};

static int mt8163_mic_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt8163_mic *mic;
	int ret;

	mic = devm_kzalloc(dev, sizeof(*mic), GFP_KERNEL);
	if (!mic)
		return -ENOMEM;

	mic->dev = dev;
	mutex_init(&mic->lock);

	mic->afe = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(mic->afe))
		return PTR_ERR(mic->afe);

	mic->spm = devm_ioremap(dev, SPM_BASE, 0x1000);
	if (!mic->spm)
		return -ENOMEM;

	mic->clk_infra = devm_clk_get(dev, "infra_audio");
	if (IS_ERR(mic->clk_infra))
		return dev_err_probe(dev, PTR_ERR(mic->clk_infra),
				     "failed to get infra_audio clk\n");

	mic->clk_audio = devm_clk_get_optional(dev, "audio_sel");
	if (IS_ERR(mic->clk_audio))
		return PTR_ERR(mic->clk_audio);

	mic->clk_intbus = devm_clk_get_optional(dev, "aud_intbus_sel");
	if (IS_ERR(mic->clk_intbus))
		return PTR_ERR(mic->clk_intbus);

	ret = clk_prepare_enable(mic->clk_infra);
	if (ret)
		return ret;
	if (mic->clk_audio) {
		ret = clk_prepare_enable(mic->clk_audio);
		if (ret)
			goto err_infra;
	}
	if (mic->clk_intbus) {
		ret = clk_prepare_enable(mic->clk_intbus);
		if (ret)
			goto err_audio;
	}

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_intbus;

	mic->dma_cpu = dmam_alloc_coherent(dev, DMA_BUF_SIZE, &mic->dma_addr,
					   GFP_KERNEL);
	if (!mic->dma_cpu) {
		ret = -ENOMEM;
		goto err_intbus;
	}

	mic->pmic = mt8163_mic_find_pmic();
	ret = mt8163_mic_spm_power_on(mic);
	if (!ret)
		writel(0x00004000, mic->afe + AUDIO_TOP_CON0);

	mic->dbg_dir = debugfs_create_dir("mt8163-mic", NULL);
	debugfs_create_file("regs", 0444, mic->dbg_dir, mic,
			    &mt8163_mic_regs_fops);
	debugfs_create_file("pmic_regs", 0444, mic->dbg_dir, mic,
			    &mt8163_mic_pmic_regs_fops);
	debugfs_create_file("pmic_afe", 0444, mic->dbg_dir, mic,
			    &mt8163_mic_pmic_afe_fops);
	debugfs_create_x32("pmic_addr", 0644, mic->dbg_dir, &mic->pmic_addr);
	debugfs_create_file("pmic_val", 0644, mic->dbg_dir, mic,
			    &mt8163_mic_pmic_val_fops);
	debugfs_create_bool("pmic_keep", 0644, mic->dbg_dir, &mic->pmic_keep);
	debugfs_create_file("capture", 0444, mic->dbg_dir, mic,
			    &mt8163_mic_capture_fops);
	debugfs_create_file("pcm", 0444, mic->dbg_dir, mic,
			    &mt8163_mic_pcm_fops);

	platform_set_drvdata(pdev, mic);
	dev_info(dev, "MT8163 mic bring-up ready (pmic=%s, dma=%pad)\n",
		 mic->pmic ? "found" : "deferred", &mic->dma_addr);
	return 0;

err_intbus:
	clk_disable_unprepare(mic->clk_intbus);
err_audio:
	clk_disable_unprepare(mic->clk_audio);
err_infra:
	clk_disable_unprepare(mic->clk_infra);
	return ret;
}

static void mt8163_mic_remove(struct platform_device *pdev)
{
	struct mt8163_mic *mic = platform_get_drvdata(pdev);

	debugfs_remove_recursive(mic->dbg_dir);
	clk_disable_unprepare(mic->clk_intbus);
	clk_disable_unprepare(mic->clk_audio);
	clk_disable_unprepare(mic->clk_infra);
}

static const struct of_device_id mt8163_mic_of_match[] = {
	{ .compatible = "mediatek,mt8163-audiosys" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt8163_mic_of_match);

static struct platform_driver mt8163_mic_driver = {
	.probe = mt8163_mic_probe,
	.remove = mt8163_mic_remove,
	.driver = {
		.name = "mt8163-mic",
		.of_match_table = mt8163_mic_of_match,
	},
};
module_platform_driver(mt8163_mic_driver);

MODULE_DESCRIPTION("MediaTek MT8163 + MT6323 microphone bring-up driver");
MODULE_LICENSE("GPL");
