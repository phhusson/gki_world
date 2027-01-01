// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT8163 AFE + MT6323 PMIC ALSA audio driver.
 *
 * Exposes standard ALSA PCM playback (DL1 -> MT6323 DAC/HP/SPK + optional
 * external speaker amp GPIO and 3.5mm analog switch GPIO), capture (MT6323
 * ADC1 internal mic or ADC2 3.5mm headset mic -> VUL), standard ALSA mixer
 * controls on /dev/snd/controlC0, and 3.5mm jack detection via snd_jack
 * (evdev SW_HEADPHONE_INSERT / SW_MICROPHONE_INSERT + ALSA jack kcontrols).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <sound/control.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/jack.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>

/* SPM legacy layout (MT8163 / MT8173) */
#define SPM_BASE			0x10006000
#define SPM_AUDIO_PWR_CON		0x029c
#define SPM_PWR_STATUS			0x060c
#define SPM_PWR_STATUS_2ND		0x0610
#define PWR_STATUS_AUDIO		BIT(24)
#define PWR_RST_B			BIT(0)
#define PWR_ISO				BIT(1)
#define PWR_ON				BIT(2)
#define PWR_ON_2ND			BIT(3)
#define PWR_CLK_DIS			BIT(4)
#define AUDIO_SRAM_PDN_BITS		GENMASK(11, 8)
#define AUDIO_SRAM_PDN_ACK_BITS		GENMASK(15, 12)

/* MT8163 AFE registers (base 0x11220000) */
#define AUDIO_TOP_CON0			0x0000
#define AFE_DAC_CON0			0x0010
#define AFE_DAC_CON1			0x0014
#define AFE_CONN1			0x0024
#define AFE_CONN2			0x0028
#define AFE_CONN3			0x002c
#define AFE_I2S_CON1			0x0034
#define AFE_DL1_BASE			0x0040
#define AFE_DL1_CUR			0x0044
#define AFE_DL1_END			0x0048
#define AFE_VUL_BASE			0x0080
#define AFE_VUL_END			0x0088
#define AFE_VUL_CUR			0x008c
#define AFE_ADDA_DL_SRC2_CON0		0x0108
#define AFE_ADDA_DL_SRC2_CON1		0x010c
#define AFE_ADDA_UL_SRC_CON0		0x0114
#define AFE_ADDA_TOP_CON0		0x0120
#define AFE_ADDA_UL_DL_CON0		0x0124
#define AFE_ADDA_NEWIF_CFG0		0x0138
#define AFE_ADDA_NEWIF_CFG1		0x013c
#define AFE_ADDA_PREDIS_CON0		0x0260
#define AFE_ADDA_PREDIS_CON1		0x0264
#define AFE_IRQ_MCU_CON			0x03a0
#define AFE_IRQ_MCU_STATUS		0x03a4
#define AFE_IRQ_MCU_CLR			0x03a8
#define AFE_IRQ_MCU_CNT1		0x03ac
#define AFE_IRQ_MCU_CNT2		0x03b0

/* MT6323 PMIC audio & ACCDET registers (via pwrap regmap) */
#define PMIC_SPK_CON0			0x0052
#define PMIC_SPK_CON2			0x0056
#define PMIC_SPK_CON9			0x0064
#define PMIC_SPK_CON12			0x006a
#define PMIC_TOP_CKPDN1_SET		0x010a
#define PMIC_TOP_CKPDN1_CLR		0x010c
#define PMIC_TOP_RST_CON_SET		0x0116
#define PMIC_TOP_RST_CON_CLR		0x0118
#define PMIC_AUDTOP_CON0		0x0700
#define PMIC_AUDTOP_CON1		0x0702
#define PMIC_AUDTOP_CON2		0x0704
#define PMIC_AUDTOP_CON3		0x0706
#define PMIC_AUDTOP_CON4		0x0708
#define PMIC_AUDTOP_CON5		0x070a
#define PMIC_AUDTOP_CON6		0x070c
#define PMIC_AUDTOP_CON7		0x070e
#define PMIC_AUDTOP_CON8		0x0710
#define PMIC_ACCDET_RSV			0x077a
#define PMIC_ACCDET_CTRL		0x077c
#define PMIC_ACCDET_STATE_SWCTRL	0x077e
#define PMIC_ACCDET_PWM_WIDTH		0x0780
#define PMIC_ACCDET_PWM_THRESH		0x0782
#define PMIC_ACCDET_EN_DELAY_NUM	0x0784
#define PMIC_ACCDET_STATE_RG		0x0794
#define PMIC_ABB_AFE_CON0		0x4000
#define PMIC_ABB_AFE_CON1		0x4002
#define PMIC_ABB_AFE_CON3		0x4006
#define PMIC_ABB_AFE_CON4		0x4008
#define PMIC_ABB_AFE_CON10		0x4014
#define PMIC_ABB_AFE_CON11		0x4016
#define PMIC_AFE_PMIC_NEWIF_CFG0	0x4024
#define PMIC_AFE_PMIC_NEWIF_CFG2	0x4028

#define MT8163_PCM_BUF_MAX		(64 * 1024)

enum mt8163_mic_source {
	MT8163_MIC_INTERNAL = 0,
	MT8163_MIC_HEADSET  = 1,
};

struct mt8163_audio {
	struct device *dev;
	void __iomem *afe;
	void __iomem *spm;
	struct regmap *pmic;
	struct clk *clk_infra;
	struct clk *clk_audio;
	struct clk *clk_intbus;
	struct gpio_desc *ext_amp_gpio;
	struct gpio_desc *hp_spk_switch_gpio;
	struct gpio_desc *jack_det_gpio;
	int irq;
	int jack_irq;

	struct snd_card *card;
	struct snd_pcm *pcm;
	struct snd_jack *jack;
	struct snd_pcm_substream *dl_substream;
	struct snd_pcm_substream *ul_substream;
	struct delayed_work jack_work;

	spinlock_t afe_lock;	/* protects AFE IRQ/DAC trigger registers */
	struct mutex pmic_lock;	/* serializes PMIC, GPIOs & stream power state */

	bool spm_powered;
	bool dl_powered;
	bool dl_spk_stage_on;
	bool ul_powered;
	bool dl_running;
	bool ul_running;
	unsigned int dl_rate;
	unsigned int ul_rate;

	/* Jack state */
	bool jack_plugged;
	bool jack_has_mic;

	/* Mixer state */
	bool speaker_switch;	/* External speaker amp + SPK Class-AB */
	bool headphone_switch;	/* 3.5mm headphone output (GPIO88=0) */
	int speaker_vol;	/* 0..11 -> SPK_CON9[11:8] (0=Mute, 1=0dB..11=13dB) */
	int hp_vol;		/* 0..7  -> -5dB..+9dB (2dB steps) */
	int mic_vol;		/* 0..5  -> 0dB..+30dB (6dB steps) */
	enum mt8163_mic_source mic_source;
};

static u32 afe_rate_code(unsigned int rate)
{
	switch (rate) {
	case 8000:  return 0;
	case 11025: return 1;
	case 12000: return 2;
	case 16000: return 4;
	case 22050: return 5;
	case 24000: return 6;
	case 32000: return 8;
	case 44100: return 9;
	case 48000: return 10;
	default:    return 10;
	}
}

static u32 dl_src2_rate_code(unsigned int rate)
{
	switch (rate) {
	case 8000:  return 0;
	case 11025: return 1;
	case 12000: return 2;
	case 16000: return 3;
	case 22050: return 4;
	case 24000: return 5;
	case 32000: return 6;
	case 44100: return 7;
	case 48000: return 8;
	default:    return 8;
	}
}

static u32 ul_src_rate_code(unsigned int rate)
{
	switch (rate) {
	case 8000:  return 0;
	case 16000: return 1;
	case 32000: return 2;
	case 48000: return 3;
	default:    return 1;
	}
}

static void afe_update_bits(struct mt8163_audio *aud, u32 reg, u32 mask, u32 val)
{
	u32 v = readl(aud->afe + reg);

	v = (v & ~mask) | (val & mask);
	writel(v, aud->afe + reg);
}

static struct regmap *mt8163_audio_find_pmic(void)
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

static int mt8163_audio_spm_power_on(struct mt8163_audio *aud)
{
	void __iomem *con = aud->spm + SPM_AUDIO_PWR_CON;
	int i;

	writel(readl(con) | PWR_ON, con);
	writel(readl(con) | PWR_ON_2ND, con);

	for (i = 0; i < 1000; i++) {
		if ((readl(aud->spm + SPM_PWR_STATUS) & PWR_STATUS_AUDIO) &&
		    (readl(aud->spm + SPM_PWR_STATUS_2ND) & PWR_STATUS_AUDIO))
			break;
		udelay(10);
	}
	if (i == 1000) {
		dev_err(aud->dev, "AUDIO MTCMOS power-on timeout\n");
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

	aud->spm_powered = true;
	return 0;
}

static void pmic_top_ctl_trigger(struct regmap *pmic)
{
	unsigned int st = 0;

	regmap_read(pmic, PMIC_ABB_AFE_CON11, &st);
	regmap_update_bits(pmic, PMIC_ABB_AFE_CON11, 0x0100,
			   ((st & 0x0001) ? 0 : 1) << 8);
}

static void pmic_dc_change_trigger(struct regmap *pmic)
{
	unsigned int st = 0;

	regmap_read(pmic, PMIC_ABB_AFE_CON11, &st);
	regmap_update_bits(pmic, PMIC_ABB_AFE_CON11, 0x0200,
			   ((st & 0x0002) ? 0 : 1) << 9);
}

static void pmic_accdet_micbias_set(struct mt8163_audio *aud, bool on)
{
	struct regmap *pmic = aud->pmic;

	if (!pmic)
		return;

	if (on) {
		regmap_write(pmic, PMIC_TOP_CKPDN1_CLR, 0x0200);
		regmap_write(pmic, PMIC_TOP_RST_CON_SET, 0x0010);
		regmap_write(pmic, PMIC_TOP_RST_CON_CLR, 0x0010);
		regmap_write(pmic, PMIC_ACCDET_RSV, 0x5a10);
		regmap_write(pmic, PMIC_ACCDET_PWM_WIDTH, 0x04ff);
		regmap_write(pmic, PMIC_ACCDET_PWM_THRESH, 0x04ff);
		regmap_write(pmic, PMIC_ACCDET_EN_DELAY_NUM, 0x81f0);
		regmap_write(pmic, PMIC_ACCDET_STATE_SWCTRL, 0x0007);
		regmap_write(pmic, PMIC_ACCDET_CTRL, 0x0001);
	} else {
		regmap_write(pmic, PMIC_ACCDET_STATE_SWCTRL, 0x0000);
		regmap_write(pmic, PMIC_ACCDET_CTRL, 0x0000);
		regmap_write(pmic, PMIC_TOP_CKPDN1_SET, 0x0200);
	}
}

static void pmic_apply_hp_vol(struct mt8163_audio *aud)
{
	unsigned int idx = 7 - clamp(aud->hp_vol, 0, 7);

	if (!aud->pmic)
		return;
	regmap_update_bits(aud->pmic, PMIC_AUDTOP_CON5, 0x7700,
			   (idx << 12) | (idx << 8));
}

static void pmic_apply_spk_vol(struct mt8163_audio *aud)
{
	unsigned int idx = clamp(aud->speaker_vol, 0, 11);

	if (!aud->pmic)
		return;
	regmap_update_bits(aud->pmic, PMIC_SPK_CON9, 0x0f00, idx << 8);
}

static void pmic_apply_mic_vol(struct mt8163_audio *aud)
{
	unsigned int idx = clamp(aud->mic_vol, 0, 5);

	if (!aud->pmic)
		return;
	regmap_update_bits(aud->pmic, PMIC_AUDTOP_CON0, 0x0070, idx << 4);
	regmap_update_bits(aud->pmic, PMIC_AUDTOP_CON1, 0x0700, idx << 8);
}

static void pmic_apply_mic_mux(struct mt8163_audio *aud)
{
	struct regmap *pmic = aud->pmic;

	if (!pmic)
		return;

	if (aud->mic_source == MT8163_MIC_HEADSET) {
		/* Headset mic on AIN1 (ADC2) + ACCDET MICBIAS1 */
		pmic_accdet_micbias_set(aud, true);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x000f, 0x0001);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON3, 0x0200, 0x0000);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON1, 0x00f0, 0x0010);
	} else {
		/* Built-in mic on AIN0 (ADC1) */
		pmic_accdet_micbias_set(aud, false);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON3, 0x0100, 0x0000);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x000f, 0x0000);
	}
}

static void mt8163_pmic_spk_stage_set(struct mt8163_audio *aud, bool on)
{
	struct regmap *pmic = aud->pmic;

	if (!pmic || aud->dl_spk_stage_on == on)
		return;

	if (on) {
		regmap_write(pmic, PMIC_AUDTOP_CON7, 0x35b0);
		regmap_write(pmic, PMIC_TOP_CKPDN1_CLR, 0x000e);
		regmap_write(pmic, PMIC_SPK_CON2, 0x0214);
		regmap_write(pmic, PMIC_SPK_CON9, 0x0400);
		regmap_write(pmic, PMIC_SPK_CON0, 0x3008);
		regmap_write(pmic, PMIC_SPK_CON0, 0x3009);
		msleep(5);
		regmap_write(pmic, PMIC_SPK_CON0, 0x3000);
		regmap_write(pmic, PMIC_SPK_CON0, 0x3005);
		regmap_write(pmic, PMIC_SPK_CON12, 0x0a00);
		pmic_apply_spk_vol(aud);
	} else {
		regmap_write(pmic, PMIC_SPK_CON0, 0x0000);
		regmap_write(pmic, PMIC_SPK_CON12, 0x0000);
		regmap_write(pmic, PMIC_TOP_CKPDN1_SET, 0x000e);
		regmap_write(pmic, PMIC_AUDTOP_CON7, 0x2500);
		regmap_write(pmic, PMIC_AUDTOP_CON7, 0x2400);
	}
	aud->dl_spk_stage_on = on;
}

static void mt8163_apply_output_routing(struct mt8163_audio *aud)
{
	/* GPIO88: 0 routes AU_HPL/AU_HPR to 3.5mm jack, 1 routes to speaker */
	if (aud->hp_spk_switch_gpio)
		gpiod_set_value_cansleep(aud->hp_spk_switch_gpio,
					 aud->headphone_switch ? 0 : 1);

	if (!aud->dl_powered) {
		if (aud->ext_amp_gpio)
			gpiod_set_value_cansleep(aud->ext_amp_gpio, 0);
		return;
	}

	if (aud->speaker_switch && !aud->headphone_switch) {
		mt8163_pmic_spk_stage_set(aud, true);
		if (aud->ext_amp_gpio) {
			gpiod_set_value_cansleep(aud->ext_amp_gpio, 1);
			msleep(25);
		}
	} else {
		if (aud->ext_amp_gpio) {
			gpiod_set_value_cansleep(aud->ext_amp_gpio, 0);
			usleep_range(500, 1000);
		}
		mt8163_pmic_spk_stage_set(aud, false);
	}
}

static void mt8163_pmic_dl_power_on(struct mt8163_audio *aud, unsigned int rate)
{
	struct regmap *pmic = aud->pmic;

	if (!pmic)
		return;

	/* Enable PMIC 26 MHz audio clock */
	regmap_write(pmic, PMIC_TOP_CKPDN1_CLR, 0x0100);
	usleep_range(250, 400);

	/* Configure PMIC digital DL interface & rate */
	regmap_write(pmic, PMIC_AFE_PMIC_NEWIF_CFG0,
		     (dl_src2_rate_code(rate) << 12) | 0x0330);
	regmap_update_bits(pmic, PMIC_ABB_AFE_CON1, 0x000f, afe_rate_code(rate));
	pmic_top_ctl_trigger(pmic);
	regmap_update_bits(pmic, PMIC_ABB_AFE_CON0, 0x0001, 0x0001);

	/* DC compensation */
	regmap_write(pmic, PMIC_ABB_AFE_CON3, 0);
	regmap_write(pmic, PMIC_ABB_AFE_CON4, 0);
	regmap_update_bits(pmic, PMIC_ABB_AFE_CON10, 0x0001, 0x0001);
	pmic_dc_change_trigger(pmic);

	/* Enable 2.4V ref, clean 1.35V VCM, audio bias, DAC, HP buffers */
	regmap_write(pmic, PMIC_AUDTOP_CON6, 0xf7f2);
	regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0xf000, 0x7000);
	regmap_write(pmic, PMIC_AUDTOP_CON5, 0x0014);
	regmap_write(pmic, PMIC_AUDTOP_CON4, 0x007c);
	msleep(10);

	/* Release HP pre-charge / depop mux, set HP buffer gain */
	regmap_write(pmic, PMIC_AUDTOP_CON6, 0xf5ba);
	regmap_write(pmic, PMIC_AUDTOP_CON5, 0x2214);
	pmic_apply_hp_vol(aud);

	aud->dl_powered = true;
	aud->dl_rate = rate;

	/* Route analog switch (GPIO88), SPK Class-AB, and external amp (GPIO28) */
	mt8163_apply_output_routing(aud);
}

static void mt8163_pmic_dl_power_off(struct mt8163_audio *aud)
{
	struct regmap *pmic = aud->pmic;

	if (!aud->dl_powered)
		return;

	if (aud->ext_amp_gpio) {
		gpiod_set_value_cansleep(aud->ext_amp_gpio, 0);
		usleep_range(500, 1000);
	}

	if (pmic) {
		mt8163_pmic_spk_stage_set(aud, false);

		/* Disable HP buffers, DAC, audio bias */
		regmap_write(pmic, PMIC_AUDTOP_CON5, 0x0014);
		regmap_write(pmic, PMIC_AUDTOP_CON6, 0xf7f2);
		regmap_write(pmic, PMIC_AUDTOP_CON4, 0x0000);
		if (!aud->ul_powered)
			regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x1000, 0x0000);
		regmap_write(pmic, PMIC_AUDTOP_CON6, 0x37e2);

		/* Disable digital DL */
		regmap_update_bits(pmic, PMIC_ABB_AFE_CON0, 0x0001, 0x0000);
		pmic_top_ctl_trigger(pmic);
		if (!aud->ul_powered)
			regmap_write(pmic, PMIC_TOP_CKPDN1_SET, 0x0100);
	}

	aud->dl_powered = false;
}

static void mt8163_pmic_ul_power_on(struct mt8163_audio *aud, unsigned int rate)
{
	struct regmap *pmic = aud->pmic;
	unsigned int ul_newif = (rate == 48000) ? 3 : 1;
	unsigned int ul_freq = (rate == 48000) ? 0x0010 : 0x0000;

	if (!pmic)
		return;

	regmap_write(pmic, PMIC_TOP_CKPDN1_CLR, 0x0100);
	regmap_write(pmic, PMIC_AFE_PMIC_NEWIF_CFG2, 0x302f | (ul_newif << 10));
	regmap_update_bits(pmic, PMIC_ABB_AFE_CON1, 0x0010, ul_freq);
	pmic_top_ctl_trigger(pmic);
	regmap_update_bits(pmic, PMIC_ABB_AFE_CON0, 0x0002, 0x0002);

	/* Power up LCH/RCH 1.4V/2.4V, select ADC1/ADC2, apply PGA gain, enable ADCs & MICBIAS */
	regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x7f80, 0x7800);
	regmap_update_bits(pmic, PMIC_AUDTOP_CON2, 0x00ff, 0x00f0);
	pmic_apply_mic_mux(aud);
	pmic_apply_mic_vol(aud);
	regmap_update_bits(pmic, PMIC_AUDTOP_CON8, 0x0008, 0x0008);
	regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x0180, 0x0180);
	regmap_update_bits(pmic, PMIC_AUDTOP_CON2, 0x0003, 0x0003);
	usleep_range(2000, 3000);

	aud->ul_powered = true;
	aud->ul_rate = rate;
}

static void mt8163_pmic_ul_power_off(struct mt8163_audio *aud)
{
	struct regmap *pmic = aud->pmic;

	if (!aud->ul_powered)
		return;

	if (pmic) {
		regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x0180, 0x0000);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON2, 0x0003, 0x0000);
		/* Keep 1.35V VCM (bit 12) enabled if DL is still powered */
		regmap_update_bits(pmic, PMIC_AUDTOP_CON0, 0x7f80,
				   aud->dl_powered ? 0x7000 : 0x6000);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON2, 0x00ff, 0x00c0);
		regmap_update_bits(pmic, PMIC_AUDTOP_CON8, 0x0008, 0x0000);
		pmic_accdet_micbias_set(aud, false);
		regmap_update_bits(pmic, PMIC_ABB_AFE_CON0, 0x0002, 0x0000);
		if (!aud->dl_powered)
			regmap_write(pmic, PMIC_TOP_CKPDN1_SET, 0x0100);
	}

	aud->ul_powered = false;
}

static void mt8163_jack_work(struct work_struct *work)
{
	struct mt8163_audio *aud = container_of(work, struct mt8163_audio,
						jack_work.work);
	bool plugged, has_mic = false;
	unsigned int st = 0, ab = 3;
	int report = 0;

	if (!aud->jack_det_gpio)
		return;

	mutex_lock(&aud->pmic_lock);
	if (!aud->pmic)
		aud->pmic = mt8163_audio_find_pmic();

	plugged = gpiod_get_value_cansleep(aud->jack_det_gpio) > 0;

	if (plugged && aud->pmic) {
		/* Briefly sample MT6323 ACCDET comparator AB[7:6] for 3-pole vs 4-pole */
		pmic_accdet_micbias_set(aud, true);
		msleep(30);
		regmap_read(aud->pmic, PMIC_ACCDET_STATE_RG, &st);
		ab = (st >> 6) & 0x3;
		has_mic = (ab == 1);
		if (!(aud->ul_powered && aud->mic_source == MT8163_MIC_HEADSET))
			pmic_accdet_micbias_set(aud, false);
	}

	aud->jack_plugged = plugged;
	aud->jack_has_mic = has_mic;

	if (plugged) {
		aud->headphone_switch = true;
		aud->speaker_switch = false;
		aud->mic_source = has_mic ? MT8163_MIC_HEADSET : MT8163_MIC_INTERNAL;
		report = SND_JACK_HEADPHONE | (has_mic ? SND_JACK_MICROPHONE : 0);
	} else {
		aud->headphone_switch = false;
		aud->speaker_switch = true;
		aud->mic_source = MT8163_MIC_INTERNAL;
		report = 0;
	}

	mt8163_apply_output_routing(aud);
	if (aud->ul_powered)
		pmic_apply_mic_mux(aud);

	mutex_unlock(&aud->pmic_lock);

	if (aud->jack)
		snd_jack_report(aud->jack, report);

	dev_info(aud->dev, "3.5mm jack: %s%s (ab=%u, rg=%#x)\n",
		 plugged ? "plugged" : "unplugged",
		 plugged ? (has_mic ? " [headset+mic]" : " [headphone]") : "",
		 ab, st);
}

static irqreturn_t mt8163_jack_irq(int irq, void *dev_id)
{
	struct mt8163_audio *aud = dev_id;

	mod_delayed_work(system_wq, &aud->jack_work, msecs_to_jiffies(100));
	return IRQ_HANDLED;
}

static void mt8163_afe_dl_stop_hw(struct mt8163_audio *aud)
{
	unsigned long flags;

	spin_lock_irqsave(&aud->afe_lock, flags);
	aud->dl_running = false;
	afe_update_bits(aud, AFE_DAC_CON0, BIT(1), 0);
	if (!aud->ul_running)
		afe_update_bits(aud, AFE_DAC_CON0, BIT(0), 0);
	afe_update_bits(aud, AFE_IRQ_MCU_CON, BIT(0), 0);
	writel(BIT(0), aud->afe + AFE_IRQ_MCU_CLR);
	afe_update_bits(aud, AFE_CONN1, BIT(21), 0);
	afe_update_bits(aud, AFE_CONN2, BIT(6), 0);
	spin_unlock_irqrestore(&aud->afe_lock, flags);
}

static void mt8163_afe_ul_stop_hw(struct mt8163_audio *aud)
{
	unsigned long flags;

	spin_lock_irqsave(&aud->afe_lock, flags);
	aud->ul_running = false;
	afe_update_bits(aud, AFE_DAC_CON0, BIT(3), 0);
	if (!aud->dl_running)
		afe_update_bits(aud, AFE_DAC_CON0, BIT(0), 0);
	afe_update_bits(aud, AFE_IRQ_MCU_CON, BIT(1), 0);
	writel(BIT(1), aud->afe + AFE_IRQ_MCU_CLR);
	afe_update_bits(aud, AFE_CONN3, BIT(0) | BIT(3), 0);
	spin_unlock_irqrestore(&aud->afe_lock, flags);
}

static void mt8163_dl_teardown(struct mt8163_audio *aud)
{
	mutex_lock(&aud->pmic_lock);
	mt8163_afe_dl_stop_hw(aud);
	afe_update_bits(aud, AFE_ADDA_DL_SRC2_CON0, BIT(0), 0);
	afe_update_bits(aud, AFE_I2S_CON1, BIT(0), 0);
	if (!aud->ul_powered)
		afe_update_bits(aud, AFE_ADDA_UL_DL_CON0, BIT(0), 0);
	mt8163_pmic_dl_power_off(aud);
	mutex_unlock(&aud->pmic_lock);
}

static void mt8163_ul_teardown(struct mt8163_audio *aud)
{
	mutex_lock(&aud->pmic_lock);
	mt8163_afe_ul_stop_hw(aud);
	afe_update_bits(aud, AFE_ADDA_UL_SRC_CON0, BIT(0), 0);
	usleep_range(150, 300);
	if (!aud->dl_powered)
		afe_update_bits(aud, AFE_ADDA_UL_DL_CON0, BIT(0), 0);
	mt8163_pmic_ul_power_off(aud);
	mutex_unlock(&aud->pmic_lock);
}

static const struct snd_pcm_hardware mt8163_dl_hw = {
	.info			= SNDRV_PCM_INFO_MMAP |
				  SNDRV_PCM_INFO_MMAP_VALID |
				  SNDRV_PCM_INFO_INTERLEAVED |
				  SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats		= SNDRV_PCM_FMTBIT_S16_LE,
	.rates			= SNDRV_PCM_RATE_8000_48000,
	.rate_min		= 8000,
	.rate_max		= 48000,
	.channels_min		= 1,
	.channels_max		= 2,
	.buffer_bytes_max	= MT8163_PCM_BUF_MAX,
	.period_bytes_min	= 256,
	.period_bytes_max	= 32768,
	.periods_min		= 2,
	.periods_max		= 64,
};

static const struct snd_pcm_hardware mt8163_ul_hw = {
	.info			= SNDRV_PCM_INFO_MMAP |
				  SNDRV_PCM_INFO_MMAP_VALID |
				  SNDRV_PCM_INFO_INTERLEAVED |
				  SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats		= SNDRV_PCM_FMTBIT_S16_LE,
	.rates			= SNDRV_PCM_RATE_8000 |
				  SNDRV_PCM_RATE_16000 |
				  SNDRV_PCM_RATE_32000 |
				  SNDRV_PCM_RATE_48000,
	.rate_min		= 8000,
	.rate_max		= 48000,
	.channels_min		= 1,
	.channels_max		= 2,
	.buffer_bytes_max	= MT8163_PCM_BUF_MAX,
	.period_bytes_min	= 256,
	.period_bytes_max	= 32768,
	.periods_min		= 2,
	.periods_max		= 64,
};

static int mt8163_pcm_open(struct snd_pcm_substream *substream)
{
	struct mt8163_audio *aud = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	int ret;

	ret = pm_runtime_resume_and_get(aud->dev);
	if (ret < 0)
		return ret;

	if (!aud->pmic)
		aud->pmic = mt8163_audio_find_pmic();

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		runtime->hw = mt8163_dl_hw;
		aud->dl_substream = substream;
	} else {
		runtime->hw = mt8163_ul_hw;
		aud->ul_substream = substream;
	}

	ret = snd_pcm_hw_constraint_step(runtime, 0,
					 SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 64);
	if (ret < 0)
		goto err_pm;
	ret = snd_pcm_hw_constraint_step(runtime, 0,
					 SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 64);
	if (ret < 0)
		goto err_pm;
	return 0;

err_pm:
	pm_runtime_put(aud->dev);
	return ret;
}

static int mt8163_pcm_close(struct snd_pcm_substream *substream)
{
	struct mt8163_audio *aud = snd_pcm_substream_chip(substream);

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		mt8163_dl_teardown(aud);
		aud->dl_substream = NULL;
	} else {
		mt8163_ul_teardown(aud);
		aud->ul_substream = NULL;
	}
	pm_runtime_put(aud->dev);
	return 0;
}

static int mt8163_pcm_hw_free(struct snd_pcm_substream *substream)
{
	struct mt8163_audio *aud = snd_pcm_substream_chip(substream);

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		mt8163_dl_teardown(aud);
	else
		mt8163_ul_teardown(aud);
	return 0;
}

static int mt8163_pcm_prepare(struct snd_pcm_substream *substream)
{
	struct mt8163_audio *aud = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	u32 base = (u32)runtime->dma_addr;
	u32 buf_bytes = frames_to_bytes(runtime, runtime->buffer_size);
	u32 rate_code = afe_rate_code(runtime->rate);

	mutex_lock(&aud->pmic_lock);
	writel(0x00004000, aud->afe + AUDIO_TOP_CON0);

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		u32 dl_mode = dl_src2_rate_code(runtime->rate);
		u32 dl_src0;

		if (aud->dl_powered && aud->dl_rate != runtime->rate)
			mt8163_pmic_dl_power_off(aud);

		/* Configure DL1 DMA buffer, rate, and channel count */
		writel(base, aud->afe + AFE_DL1_BASE);
		writel(base + buf_bytes - 1, aud->afe + AFE_DL1_END);
		afe_update_bits(aud, AFE_DAC_CON1,
				GENMASK(3, 0) | GENMASK(11, 8) | BIT(21),
				rate_code | (rate_code << 8) |
				((runtime->channels == 1) ? BIT(21) : 0));

		/* Configure ADDA DL SRC2 + I2S DAC out */
		writel(0, aud->afe + AFE_ADDA_PREDIS_CON0);
		writel(0, aud->afe + AFE_ADDA_PREDIS_CON1);
		dl_src0 = (dl_mode << 28) | (0x03 << 24) | (0x03 << 11) |
			  BIT(1) | BIT(0);
		if (dl_mode == 0 || dl_mode == 3)
			dl_src0 |= BIT(5);
		writel(dl_src0, aud->afe + AFE_ADDA_DL_SRC2_CON0);
		writel(0xf74f0000, aud->afe + AFE_ADDA_DL_SRC2_CON1);
		writel((rate_code << 8) | BIT(3) | BIT(0),
		       aud->afe + AFE_I2S_CON1);
		afe_update_bits(aud, AFE_ADDA_UL_DL_CON0, BIT(0), BIT(0));

		/* Configure IRQ1 period counter & rate */
		writel(runtime->period_size, aud->afe + AFE_IRQ_MCU_CNT1);
		afe_update_bits(aud, AFE_IRQ_MCU_CON, GENMASK(7, 4),
				rate_code << 4);

		if (!aud->dl_powered)
			mt8163_pmic_dl_power_on(aud, runtime->rate);
	} else {
		u32 ul_mode = ul_src_rate_code(runtime->rate);
		u32 ul_newif = (runtime->rate == 48000) ? 3 : 1;

		if (aud->ul_powered && aud->ul_rate != runtime->rate)
			mt8163_pmic_ul_power_off(aud);

		if (!aud->ul_powered)
			mt8163_pmic_ul_power_on(aud, runtime->rate);

		/* Configure VUL DMA buffer, rate, and channel count */
		writel(base, aud->afe + AFE_VUL_BASE);
		writel(base + buf_bytes - 1, aud->afe + AFE_VUL_END);
		afe_update_bits(aud, AFE_DAC_CON1, GENMASK(19, 16) | BIT(27),
				(rate_code << 16) |
				((runtime->channels == 1) ? BIT(27) : 0));

		/* Configure ADDA UL SRC + NEWIF */
		afe_update_bits(aud, AFE_ADDA_TOP_CON0, BIT(0), 0);
		writel((ul_mode << 19) | (ul_mode << 17) | BIT(0),
		       aud->afe + AFE_ADDA_UL_SRC_CON0);
		writel(0x03f87201, aud->afe + AFE_ADDA_NEWIF_CFG0);
		afe_update_bits(aud, AFE_ADDA_NEWIF_CFG1, GENMASK(11, 10),
				ul_newif << 10);
		afe_update_bits(aud, AFE_ADDA_UL_DL_CON0, BIT(0), BIT(0));

		/* Configure IRQ2 period counter & rate */
		writel(runtime->period_size, aud->afe + AFE_IRQ_MCU_CNT2);
		afe_update_bits(aud, AFE_IRQ_MCU_CON, GENMASK(11, 8),
				rate_code << 8);
	}

	mutex_unlock(&aud->pmic_lock);
	return 0;
}

static int mt8163_pcm_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct mt8163_audio *aud = snd_pcm_substream_chip(substream);
	unsigned long flags;

	spin_lock_irqsave(&aud->afe_lock, flags);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		switch (cmd) {
		case SNDRV_PCM_TRIGGER_START:
		case SNDRV_PCM_TRIGGER_RESUME:
			/* Connect DL1 I05->O03 and I06->O04 (0 dB shift) */
			afe_update_bits(aud, AFE_CONN1, BIT(21) | BIT(28), BIT(21));
			afe_update_bits(aud, AFE_CONN2, BIT(6) | BIT(13), BIT(6));
			writel(BIT(0), aud->afe + AFE_IRQ_MCU_CLR);
			afe_update_bits(aud, AFE_IRQ_MCU_CON, BIT(0), BIT(0));
			afe_update_bits(aud, AFE_DAC_CON0, BIT(0) | BIT(1),
					BIT(0) | BIT(1));
			aud->dl_running = true;
			break;
		case SNDRV_PCM_TRIGGER_STOP:
		case SNDRV_PCM_TRIGGER_SUSPEND:
			aud->dl_running = false;
			afe_update_bits(aud, AFE_DAC_CON0, BIT(1), 0);
			if (!aud->ul_running)
				afe_update_bits(aud, AFE_DAC_CON0, BIT(0), 0);
			afe_update_bits(aud, AFE_IRQ_MCU_CON, BIT(0), 0);
			writel(BIT(0), aud->afe + AFE_IRQ_MCU_CLR);
			afe_update_bits(aud, AFE_CONN1, BIT(21), 0);
			afe_update_bits(aud, AFE_CONN2, BIT(6), 0);
			break;
		default:
			spin_unlock_irqrestore(&aud->afe_lock, flags);
			return -EINVAL;
		}
	} else {
		switch (cmd) {
		case SNDRV_PCM_TRIGGER_START:
		case SNDRV_PCM_TRIGGER_RESUME:
			/* Connect ADDA_UL I03->O09 and I04->O10 */
			afe_update_bits(aud, AFE_CONN3, BIT(0) | BIT(3),
					BIT(0) | BIT(3));
			writel(BIT(1), aud->afe + AFE_IRQ_MCU_CLR);
			afe_update_bits(aud, AFE_IRQ_MCU_CON, BIT(1), BIT(1));
			afe_update_bits(aud, AFE_DAC_CON0, BIT(0) | BIT(3),
					BIT(0) | BIT(3));
			aud->ul_running = true;
			break;
		case SNDRV_PCM_TRIGGER_STOP:
		case SNDRV_PCM_TRIGGER_SUSPEND:
			aud->ul_running = false;
			afe_update_bits(aud, AFE_DAC_CON0, BIT(3), 0);
			if (!aud->dl_running)
				afe_update_bits(aud, AFE_DAC_CON0, BIT(0), 0);
			afe_update_bits(aud, AFE_IRQ_MCU_CON, BIT(1), 0);
			writel(BIT(1), aud->afe + AFE_IRQ_MCU_CLR);
			afe_update_bits(aud, AFE_CONN3, BIT(0) | BIT(3), 0);
			break;
		default:
			spin_unlock_irqrestore(&aud->afe_lock, flags);
			return -EINVAL;
		}
	}
	spin_unlock_irqrestore(&aud->afe_lock, flags);
	return 0;
}

static snd_pcm_uframes_t mt8163_pcm_pointer(struct snd_pcm_substream *substream)
{
	struct mt8163_audio *aud = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	u32 base = (u32)runtime->dma_addr;
	u32 buf_bytes = frames_to_bytes(runtime, runtime->buffer_size);
	u32 cur;

	cur = readl(aud->afe +
		    (substream->stream == SNDRV_PCM_STREAM_PLAYBACK ?
		     AFE_DL1_CUR : AFE_VUL_CUR));
	if (cur < base || cur >= base + buf_bytes)
		return 0;
	return bytes_to_frames(runtime, cur - base);
}

static const struct snd_pcm_ops mt8163_pcm_ops = {
	.open		= mt8163_pcm_open,
	.close		= mt8163_pcm_close,
	.hw_free	= mt8163_pcm_hw_free,
	.prepare	= mt8163_pcm_prepare,
	.trigger	= mt8163_pcm_trigger,
	.pointer	= mt8163_pcm_pointer,
};

static irqreturn_t mt8163_afe_irq(int irq, void *dev_id)
{
	struct mt8163_audio *aud = dev_id;
	u32 status;

	status = readl(aud->afe + AFE_IRQ_MCU_STATUS) & 0xff;
	if (!status) {
		writel(0x7f, aud->afe + AFE_IRQ_MCU_CLR);
		return IRQ_NONE;
	}

	writel(status, aud->afe + AFE_IRQ_MCU_CLR);

	if ((status & BIT(0)) && aud->dl_substream)
		snd_pcm_period_elapsed(aud->dl_substream);
	if ((status & BIT(1)) && aud->ul_substream)
		snd_pcm_period_elapsed(aud->ul_substream);

	return IRQ_HANDLED;
}

/* Standard ALSA mixer controls */
static int mt8163_bool_info(struct snd_kcontrol *kcontrol,
			    struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 1;
	return 0;
}

static int mt8163_spk_switch_get(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);

	ucontrol->value.integer.value[0] = aud->speaker_switch ? 1 : 0;
	return 0;
}

static int mt8163_spk_switch_put(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);
	bool val = !!ucontrol->value.integer.value[0];
	int changed = 0;

	mutex_lock(&aud->pmic_lock);
	if (aud->speaker_switch != val) {
		aud->speaker_switch = val;
		changed = 1;
		mt8163_apply_output_routing(aud);
	}
	mutex_unlock(&aud->pmic_lock);
	return changed;
}

static int mt8163_hp_switch_get(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);

	ucontrol->value.integer.value[0] = aud->headphone_switch ? 1 : 0;
	return 0;
}

static int mt8163_hp_switch_put(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);
	bool val = !!ucontrol->value.integer.value[0];
	int changed = 0;

	mutex_lock(&aud->pmic_lock);
	if (aud->headphone_switch != val) {
		aud->headphone_switch = val;
		changed = 1;
		mt8163_apply_output_routing(aud);
	}
	mutex_unlock(&aud->pmic_lock);
	return changed;
}

static int mt8163_vol_info(struct snd_kcontrol *kcontrol,
			   struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = (int)kcontrol->private_value;
	return 0;
}

static int mt8163_spk_vol_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);

	ucontrol->value.integer.value[0] = aud->speaker_vol;
	return 0;
}

static int mt8163_spk_vol_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);
	int val = clamp_t(long, ucontrol->value.integer.value[0], 0, 11);
	int changed = 0;

	mutex_lock(&aud->pmic_lock);
	if (aud->speaker_vol != val) {
		aud->speaker_vol = val;
		changed = 1;
		if (aud->dl_spk_stage_on)
			pmic_apply_spk_vol(aud);
	}
	mutex_unlock(&aud->pmic_lock);
	return changed;
}

static int mt8163_hp_vol_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);

	ucontrol->value.integer.value[0] = aud->hp_vol;
	return 0;
}

static int mt8163_hp_vol_put(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);
	int val = clamp_t(long, ucontrol->value.integer.value[0], 0, 7);
	int changed = 0;

	mutex_lock(&aud->pmic_lock);
	if (aud->hp_vol != val) {
		aud->hp_vol = val;
		changed = 1;
		if (aud->dl_powered)
			pmic_apply_hp_vol(aud);
	}
	mutex_unlock(&aud->pmic_lock);
	return changed;
}

static int mt8163_mic_vol_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);

	ucontrol->value.integer.value[0] = aud->mic_vol;
	return 0;
}

static int mt8163_mic_vol_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);
	int val = clamp_t(long, ucontrol->value.integer.value[0], 0, 5);
	int changed = 0;

	mutex_lock(&aud->pmic_lock);
	if (aud->mic_vol != val) {
		aud->mic_vol = val;
		changed = 1;
		if (aud->ul_powered)
			pmic_apply_mic_vol(aud);
	}
	mutex_unlock(&aud->pmic_lock);
	return changed;
}

static const char *const mt8163_mic_src_names[] = {
	"Internal Mic",
	"Headset Mic",
};

static int mt8163_mic_src_info(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, ARRAY_SIZE(mt8163_mic_src_names),
				 mt8163_mic_src_names);
}

static int mt8163_mic_src_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);

	ucontrol->value.enumerated.item[0] = aud->mic_source;
	return 0;
}

static int mt8163_mic_src_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct mt8163_audio *aud = snd_kcontrol_chip(kcontrol);
	unsigned int val = ucontrol->value.enumerated.item[0];
	int changed = 0;

	if (val >= ARRAY_SIZE(mt8163_mic_src_names))
		return -EINVAL;

	mutex_lock(&aud->pmic_lock);
	if (aud->mic_source != val) {
		aud->mic_source = val;
		changed = 1;
		if (aud->ul_powered)
			pmic_apply_mic_mux(aud);
	}
	mutex_unlock(&aud->pmic_lock);
	return changed;
}

static const struct snd_kcontrol_new mt8163_mixer_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Speaker Playback Switch",
		.info  = mt8163_bool_info,
		.get   = mt8163_spk_switch_get,
		.put   = mt8163_spk_switch_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Headphone Playback Switch",
		.info  = mt8163_bool_info,
		.get   = mt8163_hp_switch_get,
		.put   = mt8163_hp_switch_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Speaker Playback Volume",
		.info  = mt8163_vol_info,
		.get   = mt8163_spk_vol_get,
		.put   = mt8163_spk_vol_put,
		.private_value = 11,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Headphone Playback Volume",
		.info  = mt8163_vol_info,
		.get   = mt8163_hp_vol_get,
		.put   = mt8163_hp_vol_put,
		.private_value = 7,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Mic Capture Volume",
		.info  = mt8163_vol_info,
		.get   = mt8163_mic_vol_get,
		.put   = mt8163_mic_vol_put,
		.private_value = 5,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Mic Capture Source",
		.info  = mt8163_mic_src_info,
		.get   = mt8163_mic_src_get,
		.put   = mt8163_mic_src_put,
	},
};

static int mt8163_audio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt8163_audio *aud;
	struct snd_card *card;
	int i, ret;

	aud = devm_kzalloc(dev, sizeof(*aud), GFP_KERNEL);
	if (!aud)
		return -ENOMEM;

	aud->dev = dev;
	spin_lock_init(&aud->afe_lock);
	mutex_init(&aud->pmic_lock);
	INIT_DELAYED_WORK(&aud->jack_work, mt8163_jack_work);
	aud->speaker_switch = true;
	aud->headphone_switch = false;
	aud->speaker_vol = 8;	/* +10 dB Class-AB SPK PGA */
	aud->hp_vol = 5;	/* +5 dB HP buffer */
	aud->mic_vol = 3;	/* +18 dB Mic PGA */
	aud->mic_source = MT8163_MIC_INTERNAL;

	aud->afe = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(aud->afe))
		return PTR_ERR(aud->afe);

	aud->spm = devm_ioremap(dev, SPM_BASE, 0x1000);
	if (!aud->spm)
		return -ENOMEM;

	aud->irq = platform_get_irq(pdev, 0);
	if (aud->irq < 0)
		return aud->irq;

	aud->ext_amp_gpio = devm_gpiod_get_optional(dev, "ext-amp",
						    GPIOD_OUT_LOW);
	if (IS_ERR(aud->ext_amp_gpio))
		return dev_err_probe(dev, PTR_ERR(aud->ext_amp_gpio),
				     "failed to get ext-amp gpio\n");

	aud->hp_spk_switch_gpio = devm_gpiod_get_optional(dev, "hp-spk-switch",
							  GPIOD_OUT_HIGH);
	if (IS_ERR(aud->hp_spk_switch_gpio))
		return dev_err_probe(dev, PTR_ERR(aud->hp_spk_switch_gpio),
				     "failed to get hp-spk-switch gpio\n");

	aud->jack_det_gpio = devm_gpiod_get_optional(dev, "jack-detect",
						     GPIOD_IN);
	if (IS_ERR(aud->jack_det_gpio))
		return dev_err_probe(dev, PTR_ERR(aud->jack_det_gpio),
				     "failed to get jack-detect gpio\n");

	aud->clk_infra = devm_clk_get(dev, "infra_audio");
	if (IS_ERR(aud->clk_infra))
		return dev_err_probe(dev, PTR_ERR(aud->clk_infra),
				     "failed to get infra_audio clk\n");

	aud->clk_audio = devm_clk_get_optional(dev, "audio_sel");
	if (IS_ERR(aud->clk_audio))
		return PTR_ERR(aud->clk_audio);

	aud->clk_intbus = devm_clk_get_optional(dev, "aud_intbus_sel");
	if (IS_ERR(aud->clk_intbus))
		return PTR_ERR(aud->clk_intbus);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	if (!dev->pm_domain) {
		ret = mt8163_audio_spm_power_on(aud);
		if (ret)
			return ret;
	}

	platform_set_drvdata(pdev, aud);

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;

	writel(0x00004000, aud->afe + AUDIO_TOP_CON0);
	writel(0, aud->afe + AFE_IRQ_MCU_CON);
	writel(0x7f, aud->afe + AFE_IRQ_MCU_CLR);
	pm_runtime_put(dev);

	aud->pmic = mt8163_audio_find_pmic();

	ret = devm_request_irq(dev, aud->irq, mt8163_afe_irq, 0,
			       dev_name(dev), aud);
	if (ret)
		return ret;

	ret = snd_card_new(dev, SNDRV_DEFAULT_IDX1, "mt8163audio",
			   THIS_MODULE, 0, &card);
	if (ret)
		return ret;

	strscpy(card->driver, "mt8163-audio", sizeof(card->driver));
	strscpy(card->shortname, "MT8163 Audio", sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "MediaTek MT8163 AFE + MT6323 Audio");
	aud->card = card;

	ret = snd_pcm_new(card, "MT8163 PCM", 0, 1, 1, &aud->pcm);
	if (ret)
		goto err_card;
	aud->pcm->private_data = aud;
	strscpy(aud->pcm->name, "MT8163 AFE", sizeof(aud->pcm->name));
	snd_pcm_set_ops(aud->pcm, SNDRV_PCM_STREAM_PLAYBACK, &mt8163_pcm_ops);
	snd_pcm_set_ops(aud->pcm, SNDRV_PCM_STREAM_CAPTURE, &mt8163_pcm_ops);

	snd_pcm_set_managed_buffer_all(aud->pcm, SNDRV_DMA_TYPE_DEV, dev,
				       MT8163_PCM_BUF_MAX, MT8163_PCM_BUF_MAX);

	for (i = 0; i < ARRAY_SIZE(mt8163_mixer_controls); i++) {
		ret = snd_ctl_add(card, snd_ctl_new1(&mt8163_mixer_controls[i],
						     aud));
		if (ret)
			goto err_card;
	}

	if (aud->jack_det_gpio) {
		ret = snd_jack_new(card, "Headset", SND_JACK_HEADSET,
				   &aud->jack, false, false);
		if (ret)
			goto err_card;

		ret = snd_jack_add_new_kctl(aud->jack, "Headphone",
					    SND_JACK_HEADPHONE);
		if (ret)
			goto err_card;

		ret = snd_jack_add_new_kctl(aud->jack, "Headset Mic",
					    SND_JACK_MICROPHONE);
		if (ret)
			goto err_card;

		aud->jack_irq = gpiod_to_irq(aud->jack_det_gpio);
		if (aud->jack_irq > 0) {
			ret = devm_request_threaded_irq(dev, aud->jack_irq,
							NULL, mt8163_jack_irq,
							IRQF_TRIGGER_RISING |
							IRQF_TRIGGER_FALLING |
							IRQF_ONESHOT,
							"mt8163-jack", aud);
			if (ret)
				dev_warn(dev, "jack irq %d request failed: %d\n",
					 aud->jack_irq, ret);
		}
	}

	ret = snd_card_register(card);
	if (ret)
		goto err_card;

	if (aud->jack_det_gpio)
		schedule_delayed_work(&aud->jack_work, msecs_to_jiffies(200));

	dev_info(dev, "MT8163 ALSA audio registered (irq=%d, jack_irq=%d, pmic=%s, ext_amp=%s, hp_sw=%s)\n",
		 aud->irq, aud->jack_irq, aud->pmic ? "found" : "deferred",
		 aud->ext_amp_gpio ? "yes" : "no",
		 aud->hp_spk_switch_gpio ? "yes" : "no");
	return 0;

err_card:
	snd_card_free(card);
	return ret;
}

static int mt8163_audio_runtime_resume(struct device *dev)
{
	struct mt8163_audio *aud = dev_get_drvdata(dev);
	int ret;

	ret = clk_prepare_enable(aud->clk_infra);
	if (ret)
		return ret;
	if (aud->clk_audio) {
		ret = clk_prepare_enable(aud->clk_audio);
		if (ret)
			goto err_infra;
	}
	if (aud->clk_intbus) {
		ret = clk_prepare_enable(aud->clk_intbus);
		if (ret)
			goto err_audio;
	}
	return 0;

err_audio:
	clk_disable_unprepare(aud->clk_audio);
err_infra:
	clk_disable_unprepare(aud->clk_infra);
	return ret;
}

static int mt8163_audio_runtime_suspend(struct device *dev)
{
	struct mt8163_audio *aud = dev_get_drvdata(dev);

	clk_disable_unprepare(aud->clk_intbus);
	clk_disable_unprepare(aud->clk_audio);
	clk_disable_unprepare(aud->clk_infra);
	return 0;
}

static const struct dev_pm_ops mt8163_audio_pm_ops = {
	RUNTIME_PM_OPS(mt8163_audio_runtime_suspend,
		       mt8163_audio_runtime_resume, NULL)
};

static void mt8163_audio_remove(struct platform_device *pdev)
{
	struct mt8163_audio *aud = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&aud->jack_work);
	if (pm_runtime_resume_and_get(&pdev->dev) == 0) {
		mt8163_dl_teardown(aud);
		mt8163_ul_teardown(aud);
		pm_runtime_put_sync(&pdev->dev);
	}
	snd_card_free(aud->card);
}

static const struct of_device_id mt8163_audio_of_match[] = {
	{ .compatible = "mediatek,mt8163-audiosys" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt8163_audio_of_match);

static struct platform_driver mt8163_audio_driver = {
	.probe = mt8163_audio_probe,
	.remove = mt8163_audio_remove,
	.driver = {
		.name = "mt8163-audio",
		.of_match_table = mt8163_audio_of_match,
		.pm = pm_ptr(&mt8163_audio_pm_ops),
	},
};
module_platform_driver(mt8163_audio_driver);

MODULE_DESCRIPTION("MediaTek MT8163 AFE + MT6323 PMIC ALSA audio driver");
MODULE_LICENSE("GPL");
