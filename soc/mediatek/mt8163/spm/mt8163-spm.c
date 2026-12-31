// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT8163 System Power Manager (SPM) suspend-to-RAM ("deep") driver.
 *
 * Drives the MT8163 SPM PCM sequencer (0x10006000) with the stock suspend
 * microcode ("mt8163_spm_suspend.bin") and coordinates with ATF PSCI
 * CPU_SUSPEND(0x02010000) for full CPU0 + cluster + INFRA + DDRPHY + DRAM
 * S3 sleep.
 */

#define pr_fmt(fmt) "mt8163-spm: " fmt

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/psci.h>
#include <linux/seq_file.h>
#include <linux/suspend.h>

#include <asm/barrier.h>
#include <asm/sysreg.h>

#define MT8163_TOPCKGEN_BASE		0x10000000UL
#define MT8163_TOPCKGEN_SIZE		0x1000UL
#define MT8163_INFRACFG_BASE		0x10001000UL
#define MT8163_INFRACFG_SIZE		0x1000UL
#define MT8163_DRAMC_AO_BASE		0x10004000UL
#define MT8163_DRAMC_AO_SIZE		0x1000UL
#define MT8163_TOPRGU_BASE		0x10007000UL
#define MT8163_TOPRGU_SIZE		0x1000UL
#define MT8163_PWRAP_BASE		0x1000d000UL
#define MT8163_PWRAP_SIZE		0x1000UL
#define MT8163_MCUCFG_BASE		0x10200000UL
#define MT8163_MCUCFG_SIZE		0x1000UL

/* Hardware DCM register offsets (matching stock MT8163 mt_dcm_init) */
#define TOPCKGEN_CLK_CFG_0		0x040
#define INFRA_TOP_DCMCTL		0x010
#define INFRA_BUS_DCM_CTRL		0x070
#define PERI_BUS_DCM_CTRL		0x074
#define MEM_DCM_CTRL			0x078
#define DFS_MEM_DCM_CTRL		0x07c
#define DRAMC_PD_CTRL			0x1dc
#define DRAMC_CLKCTRL			0x828

/* SPM register offsets */
#define SPM_POWERON_CONFIG_EN		0x000
#define SPM_POWER_ON_VAL0		0x010
#define SPM_POWER_ON_VAL1		0x014
#define SPM_CLK_SETTLE			0x100
#define SPM_PCM_CON0			0x310
#define SPM_PCM_CON1			0x314
#define SPM_PCM_IM_PTR			0x318
#define SPM_PCM_IM_LEN			0x31c
#define SPM_PCM_REG_DATA_INI		0x320
#define SPM_PCM_EVENT_VECTOR0		0x340
#define SPM_PCM_EVENT_VECTOR1		0x344
#define SPM_PCM_EVENT_VECTOR2		0x348
#define SPM_PCM_EVENT_VECTOR3		0x34c
#define SPM_PCM_MAS_PAUSE_MASK		0x354
#define SPM_PCM_PWR_IO_EN		0x358
#define SPM_PCM_TIMER_VAL		0x35c
#define SPM_PCM_TIMER_OUT		0x360
#define SPM_PCM_REG12_DATA		0x3b0
#define SPM_PCM_REG13_DATA		0x3b4
#define SPM_PCM_REG15_DATA		0x3bc
#define SPM_PCM_EVENT_REG_STA		0x3c0
#define SPM_PCM_FSM_STA			0x3c4
#define SPM_PCM_EVENT_VECTOR4		0x3d0
#define SPM_PCM_EVENT_VECTOR5		0x3d4
#define SPM_PCM_EVENT_VECTOR6		0x3d8
#define SPM_PCM_EVENT_VECTOR7		0x3dc
#define SPM_PCM_SW_INT_CLEAR		0x3e4
#define SPM_CLK_CON			0x400
#define SPM_AP_STANBY_CON		0x608
#define SPM_PWR_STATUS			0x60c
#define SPM_PWR_STATUS_2ND		0x610
#define SPM_SLEEP_WAKEUP_EVENT_MASK	0x810
#define SPM_SLEEP_CPU_WAKEUP_EVENT	0x814
#define SPM_PCM_WDT_TIMER_VAL		0x824
#define SPM_SLEEP_ISR_MASK		0x900
#define SPM_SLEEP_ISR_STATUS		0x904
#define SPM_SLEEP_ISR_RAW_STA		0x910
#define SPM_PCM_RSV_CON			0xb00
#define SPM_PCM_FLAGS			0xb08
#define SPM_PCM_SRC_REQ			0xb0c
#define SPM_PCM_WDT_LATCH		0xb60
#define SPM_SLEEP_TWAM_CON		0xb68
#define SPM_PCM_WDT_LATCH_0		0xb6c
#define SPM_SLEEP_WAKEUP_EVENT_EXT0	0xf00

#define SPM_PROJECT_CODE		0x0b160000U
#define SPM_PCM_FSM_IDLE		0x00048490U
#define SPM_CPU123_PWR_MASK		0x00001c00U /* bits 10..12 */

/* PCM_FLAGS bits */
#define SPM_FLAG_CPU_PDN_DIS		BIT(0)
#define SPM_FLAG_INFRA_PDN_DIS		BIT(1)
#define SPM_FLAG_DDRPHY_PDN_DIS		BIT(2)
#define SPM_FLAG_DEFAULT		0x01000038U /* full S3 deep sleep */

/* Default wakeup sources: PCM timer (SPM_MERGE), KP, CONN2AP, EINT, CONN_WDT, MD32_SPM, USB, ALL_MD32 */
#define SPM_WAKE_SRC_DEFAULT		0x1000c4e7U

/* TOPRGU watchdog registers */
#define WDT_MODE			0x000
#define WDT_MODE_KEY			0x22000000U
#define WDT_MODE_EN			BIT(0)
#define WDT_RESTART			0x008
#define WDT_RESTART_KEY			0x00001971U

/* PWRAP DVFS/SPM command slots (0x1000d0e8..0x1000d124) */
#define PWRAP_DVFS_ADR0			0x0e8
#define PWRAP_DVFS_WDATA0		0x0ec

/* MCUCFG registers (0x10200000) */
#define MCUCFG_MP0_AXI_CONFIG		0x02c
#define MCUCFG_INTPOL_BASE		0x620
#define MCUCFG_INTPOL_REGS		8

/* PSCI cluster power-down state matching stock MT8163 ATF */
#define MT8163_PSCI_CLUSTER_PDN		0x02010000U

#define MT8163_SPM_FW_NAME		"mt8163_spm_suspend.bin"
#define MT8163_SPM_FW_MAX_BYTES		8192

struct mt8163_spm_wake_status {
	u32 assert_pc;
	u32 r12;
	u32 raw_sta;
	u32 r13;
	u32 timer_out;
	u32 debug_flag;
	u32 event_reg;
	u32 isr;
	u32 fsm_sta;
	int dormant_ret;
};

struct mt8163_spm {
	struct platform_device *pdev;
	void __iomem *base;
	void __iomem *topckgen_base;
	void __iomem *infracfg_base;
	void __iomem *dramc_base;
	void __iomem *wdt_base;
	void __iomem *pwrap_base;
	void __iomem *mcucfg_base;
	struct clk *scp_clk;
	bool scp_clk_enabled;
	int irq;

	void *pcm_buf;
	dma_addr_t pcm_dma;
	u32 pcm_words;
	bool fw_loaded;

	u32 pcm_flags;
	u32 wake_src;
	u32 timer_sec;
	u32 pause_wdt;

	u64 suspend_count;
	struct mt8163_spm_wake_status last_wake;
	struct dentry *dbg_dir;
};

static struct mt8163_spm *g_spm;

static inline u32 spm_read(struct mt8163_spm *spm, u32 reg)
{
	return readl(spm->base + reg);
}

static inline void spm_write(struct mt8163_spm *spm, u32 reg, u32 val)
{
	writel(val, spm->base + reg);
}

static int mt8163_spm_reset_pcm(struct mt8163_spm *spm)
{
	int tries;

	spm_write(spm, SPM_PCM_CON0, SPM_PROJECT_CODE | 0x8000);
	spm_write(spm, SPM_PCM_CON0, SPM_PROJECT_CODE | 0x0000);

	for (tries = 0; tries < 1000; tries++) {
		if (spm_read(spm, SPM_PCM_FSM_STA) == SPM_PCM_FSM_IDLE)
			return 0;
		udelay(1);
	}

	pr_err("PCM reset timeout (fsm_sta=0x%08x)\n",
	       spm_read(spm, SPM_PCM_FSM_STA));
	return -ETIMEDOUT;
}

static int mt8163_spm_hw_init(struct mt8163_spm *spm)
{
	int ret;

	spm_write(spm, SPM_POWERON_CONFIG_EN, SPM_PROJECT_CODE | 0x1);
	spm_write(spm, SPM_POWER_ON_VAL0, 0x0);
	spm_write(spm, SPM_POWER_ON_VAL1, 0x61015830);
	spm_write(spm, SPM_PCM_PWR_IO_EN, 0x0);

	ret = mt8163_spm_reset_pcm(spm);
	if (ret)
		return ret;

	spm_write(spm, SPM_PCM_CON0, SPM_PROJECT_CODE | 0x0008);
	spm_write(spm, SPM_PCM_CON1, SPM_PROJECT_CODE | 0x1c08);
	spm_write(spm, SPM_PCM_IM_PTR, 0x0);
	spm_write(spm, SPM_PCM_IM_LEN, 0x0);

	spm_write(spm, SPM_CLK_CON, 0x0004004c);
	spm_write(spm, SPM_PCM_SRC_REQ, 0x3c);
	spm_write(spm, SPM_AP_STANBY_CON,
		  spm_read(spm, SPM_AP_STANBY_CON) | BIT(25));

	spm_write(spm, SPM_SLEEP_ISR_MASK, 0xff0c);
	spm_write(spm, SPM_SLEEP_ISR_STATUS, 0x0c);
	spm_write(spm, SPM_PCM_SW_INT_CLEAR, 0xff);

	return 0;
}

static void mt8163_spm_load_pwrap_phase1(struct mt8163_spm *spm)
{
	/* Stock MT8163 PMIC_WRAP_PHASE_SUSPEND command table (MT6323) */
	static const u32 phase1[8][2] = {
		{ 0x04b4, 0x0001 },
		{ 0x04b4, 0x0000 },
		{ 0x0a34, 0x0002 },
		{ 0x0a34, 0x0000 },
		{ 0x0220, 0x0048 },
		{ 0x0220, 0x0038 },
		{ 0x04b0, 0x0002 },
		{ 0x04b0, 0x0000 },
	};
	int i;

	if (!spm->pwrap_base)
		return;

	for (i = 0; i < 8; i++) {
		writel(phase1[i][0], spm->pwrap_base + PWRAP_DVFS_ADR0 + i * 8);
		writel(phase1[i][1], spm->pwrap_base + PWRAP_DVFS_WDATA0 + i * 8);
	}
	wmb();
}

static int mt8163_spm_load_firmware(struct mt8163_spm *spm)
{
	const struct firmware *fw;
	int ret;

	if (spm->fw_loaded)
		return 0;

	ret = request_firmware(&fw, MT8163_SPM_FW_NAME, &spm->pdev->dev);
	if (ret) {
		pr_err("failed to load %s (%d)\n", MT8163_SPM_FW_NAME, ret);
		return ret;
	}

	if (fw->size == 0 || (fw->size % 4) != 0 ||
	    fw->size > MT8163_SPM_FW_MAX_BYTES) {
		pr_err("invalid firmware size %zu\n", fw->size);
		release_firmware(fw);
		return -EINVAL;
	}

	if (!spm->pcm_buf) {
		spm->pcm_buf = dma_alloc_coherent(&spm->pdev->dev,
						  MT8163_SPM_FW_MAX_BYTES,
						  &spm->pcm_dma, GFP_KERNEL);
		if (!spm->pcm_buf) {
			release_firmware(fw);
			return -ENOMEM;
		}
		if (spm->pcm_dma > U32_MAX) {
			pr_err("PCM DMA addr %pad exceeds 32-bit\n",
			       &spm->pcm_dma);
			dma_free_coherent(&spm->pdev->dev,
					  MT8163_SPM_FW_MAX_BYTES,
					  spm->pcm_buf, spm->pcm_dma);
			spm->pcm_buf = NULL;
			release_firmware(fw);
			return -EOVERFLOW;
		}
	}

	memcpy(spm->pcm_buf, fw->data, fw->size);
	wmb();
	spm->pcm_words = fw->size / 4;
	spm->fw_loaded = true;
	release_firmware(fw);

	pr_info("loaded %s (%u words @ dma %pad)\n",
		MT8163_SPM_FW_NAME, spm->pcm_words, &spm->pcm_dma);
	return 0;
}

static int mt8163_spm_enter_dormant(struct mt8163_spm *spm)
{
	u32 intpol[MCUCFG_INTPOL_REGS];
	u64 cntp_ctl, cntp_tval, cntv_ctl, cntv_tval;
	int i, ret;

	/*
	 * syscore_suspend() already invoked cpu_pm_enter() and
	 * cpu_cluster_pm_enter() (saving GIC CPU/dist & cntkctl_el1).
	 * Save MT8163 sysirq polarity registers and stop generic timers.
	 */
	for (i = 0; i < MCUCFG_INTPOL_REGS; i++)
		intpol[i] = readl(spm->mcucfg_base + MCUCFG_INTPOL_BASE + i * 4);

	cntp_ctl = read_sysreg(cntp_ctl_el0);
	cntp_tval = read_sysreg(cntp_tval_el0);
	cntv_ctl = read_sysreg(cntv_ctl_el0);
	cntv_tval = read_sysreg(cntv_tval_el0);

	write_sysreg(0, cntp_ctl_el0);
	write_sysreg(0, cntv_ctl_el0);
	isb();

	ret = psci_cpu_suspend_enter(MT8163_PSCI_CLUSTER_PDN);

	for (i = 0; i < MCUCFG_INTPOL_REGS; i++)
		writel(intpol[i], spm->mcucfg_base + MCUCFG_INTPOL_BASE + i * 4);

	write_sysreg(cntp_tval, cntp_tval_el0);
	write_sysreg(cntp_ctl, cntp_ctl_el0);
	write_sysreg(cntv_tval, cntv_tval_el0);
	write_sysreg(cntv_ctl, cntv_ctl_el0);
	isb();

	return ret;
}

static int mt8163_spm_begin(suspend_state_t state)
{
	struct mt8163_spm *spm = g_spm;
	int ret;

	if (state != PM_SUSPEND_MEM)
		return 0;

	ret = mt8163_spm_load_firmware(spm);
	if (ret)
		return ret;

	if (spm->scp_clk && !spm->scp_clk_enabled) {
		ret = clk_prepare_enable(spm->scp_clk);
		if (ret)
			return ret;
		spm->scp_clk_enabled = true;
	}

	return 0;
}

static void mt8163_dcm_enable(struct mt8163_spm *spm)
{
	u32 val, mem_sel;

	/* DRAMC/DDRPHY dynamic clock gating (PHYCLKDYNGEN) */
	if (spm->dramc_base) {
		val = readl(spm->dramc_base + DRAMC_PD_CTRL);
		writel(val | BIT(25), spm->dramc_base + DRAMC_PD_CTRL);
		val = readl(spm->dramc_base + DRAMC_CLKCTRL);
		writel(val | BIT(25), spm->dramc_base + DRAMC_CLKCTRL);
	}

	if (!spm->infracfg_base)
		return;

	/* ARMCORE WFI clock-divider DCM */
	val = readl(spm->infracfg_base + INFRA_TOP_DCMCTL);
	writel(val | 0x70u, spm->infracfg_base + INFRA_TOP_DCMCTL);

	/* INFRA & PERI bus DCM + PMIC/USB/ICUSB/AUDIO DCM */
	val = readl(spm->infracfg_base + INFRA_BUS_DCM_CTRL);
	writel((val & ~0x3u) | 0x3u, spm->infracfg_base + INFRA_BUS_DCM_CTRL);

	val = readl(spm->infracfg_base + PERI_BUS_DCM_CTRL);
	writel((val & ~0x3u) | 0x3u | 0x30600000u,
	       spm->infracfg_base + PERI_BUS_DCM_CTRL);

	/* EMI / MEM / DFS_MEM DCM (1-PLL vs 3-PLL mode per CLK_CFG_0[9:8]) */
	mem_sel = spm->topckgen_base ?
		  ((readl(spm->topckgen_base + TOPCKGEN_CLK_CFG_0) >> 8) & 0x3u) :
		  0;

	val = readl(spm->infracfg_base + MEM_DCM_CTRL);
	val = (val & 0xfc008001u) | (mem_sel == 2 ? 0x03e003beu : 0x03e0033eu);
	writel(val, spm->infracfg_base + MEM_DCM_CTRL);
	writel(val | BIT(0), spm->infracfg_base + MEM_DCM_CTRL);
	writel(val & ~BIT(0), spm->infracfg_base + MEM_DCM_CTRL);

	val = readl(spm->infracfg_base + DFS_MEM_DCM_CTRL);
	val = (val & 0xef008001u) | 0x10e0033eu;
	writel(val, spm->infracfg_base + DFS_MEM_DCM_CTRL);
	writel(val | BIT(0), spm->infracfg_base + DFS_MEM_DCM_CTRL);
	val &= ~BIT(0);
	writel(val, spm->infracfg_base + DFS_MEM_DCM_CTRL);
	if (mem_sel != 2)
		writel(val | BIT(31), spm->infracfg_base + DFS_MEM_DCM_CTRL);
}

static void mt8163_spm_end(void)
{
	struct mt8163_spm *spm = g_spm;

	if (spm)
		mt8163_dcm_enable(spm);
	if (spm && spm->scp_clk_enabled) {
		clk_disable_unprepare(spm->scp_clk);
		spm->scp_clk_enabled = false;
	}
}

static int mt8163_spm_enter(suspend_state_t state)
{
	struct mt8163_spm *spm = g_spm;
	u32 pwr, pwr2, con0, con1, timer_val, wdt_mode = 0;
	u32 flags = spm->pcm_flags;
	int i, ret = 0;

	if (state != PM_SUSPEND_MEM)
		return -EINVAL;

	if (!spm->fw_loaded)
		return -ENOENT;

	pwr = spm_read(spm, SPM_PWR_STATUS);
	pwr2 = spm_read(spm, SPM_PWR_STATUS_2ND);
	if ((pwr & SPM_CPU123_PWR_MASK) || (pwr2 & SPM_CPU123_PWR_MASK)) {
		pr_err("CPU1-3 still powered (pwr=0x%08x pwr2=0x%08x)\n",
		       pwr, pwr2);
		return -EBUSY;
	}

	/* Kick (and optionally pause) TOPRGU watchdog across sleep */
	if (spm->wdt_base) {
		writel(WDT_RESTART_KEY, spm->wdt_base + WDT_RESTART);
		if (spm->pause_wdt) {
			wdt_mode = readl(spm->wdt_base + WDT_MODE);
			writel(WDT_MODE_KEY | (wdt_mode & ~WDT_MODE_EN),
			       spm->wdt_base + WDT_MODE);
		}
	}

	mt8163_spm_load_pwrap_phase1(spm);

	spm_write(spm, SPM_POWERON_CONFIG_EN, SPM_PROJECT_CODE | 0x1);
	spm_write(spm, SPM_CLK_SETTLE, 0x80);

	/* __spm_reset_and_init_pcm */
	ret = mt8163_spm_reset_pcm(spm);
	if (ret)
		goto restore_wdt;

	spm_write(spm, SPM_PCM_CON0, SPM_PROJECT_CODE | 0x0008);
	con1 = spm_read(spm, SPM_PCM_CON1) & 0x300;
	spm_write(spm, SPM_PCM_CON1, con1 | SPM_PROJECT_CODE | 0x5c48);

	/* __spm_kick_im_to_fetch */
	spm_write(spm, SPM_PCM_IM_PTR, lower_32_bits(spm->pcm_dma));
	spm_write(spm, SPM_PCM_IM_LEN, spm->pcm_words - 1);
	con0 = spm_read(spm, SPM_PCM_CON0) & ~0x3U;
	spm_write(spm, SPM_PCM_CON0, con0 | SPM_PROJECT_CODE | 0x2);
	spm_write(spm, SPM_PCM_CON0, con0 | SPM_PROJECT_CODE | 0x0);

	/* __spm_init_pcm_register */
	spm_write(spm, SPM_PCM_REG_DATA_INI, spm_read(spm, SPM_POWER_ON_VAL0));
	spm_write(spm, SPM_PCM_PWR_IO_EN, 0x10000);
	spm_write(spm, SPM_PCM_PWR_IO_EN, 0x0);
	spm_write(spm, SPM_PCM_REG_DATA_INI, spm_read(spm, SPM_POWER_ON_VAL1));
	spm_write(spm, SPM_PCM_PWR_IO_EN, 0x800000);
	spm_write(spm, SPM_PCM_PWR_IO_EN, 0x0);

	/* __spm_init_event_vector (MT8163 pcm_suspend_v00.04_mt8163_20151222_v8) */
	spm_write(spm, SPM_PCM_EVENT_VECTOR0, 0x0000002b);
	spm_write(spm, SPM_PCM_EVENT_VECTOR1, 0x003b002c);
	spm_write(spm, SPM_PCM_EVENT_VECTOR2, 0x007f003e);
	spm_write(spm, SPM_PCM_EVENT_VECTOR3, 0x00c7003f);
	spm_write(spm, SPM_PCM_EVENT_VECTOR4, 0x0);
	spm_write(spm, SPM_PCM_EVENT_VECTOR5, 0x0);
	spm_write(spm, SPM_PCM_EVENT_VECTOR6, 0x0);
	spm_write(spm, SPM_PCM_EVENT_VECTOR7, 0x0);

	/* __spm_set_power_control */
	spm_write(spm, SPM_AP_STANBY_CON,
		  (spm_read(spm, SPM_AP_STANBY_CON) & BIT(25)) | 0x00a30010);
	spm_write(spm, SPM_PCM_SRC_REQ, 0x0);
	spm_write(spm, SPM_SLEEP_TWAM_CON, 0x1f);
	for (i = 0; i < 8; i++)
		spm_write(spm, SPM_SLEEP_WAKEUP_EVENT_EXT0 + i * 4, 0x1);

	/* __spm_set_wakeup_event */
	timer_val = spm->timer_sec ? spm->timer_sec * 32768U : 0x0a8c0000U;
	spm_write(spm, SPM_PCM_TIMER_VAL, timer_val);
	spm_write(spm, SPM_PCM_CON1,
		  spm_read(spm, SPM_PCM_CON1) | SPM_PROJECT_CODE | 0x0020);
	spm_write(spm, SPM_SLEEP_WAKEUP_EVENT_MASK, ~spm->wake_src);
	spm_write(spm, SPM_SLEEP_ISR_MASK,
		  (spm_read(spm, SPM_SLEEP_ISR_MASK) & 0x4) | 0xfe00);

	/* Arm PCM WDT (30s past PCM timer) */
	con1 = spm_read(spm, SPM_PCM_CON1) & ~0x300U;
	spm_write(spm, SPM_PCM_CON1, con1 | SPM_PROJECT_CODE);
	spm_write(spm, SPM_PCM_WDT_TIMER_VAL, timer_val + 0xf0000U);
	spm_write(spm, SPM_PCM_CON1, con1 | SPM_PROJECT_CODE | 0x100);
	spm_write(spm, SPM_PCM_WDT_LATCH, 0x0);

	/* __spm_kick_pcm_to_run */
	spm_write(spm, SPM_PCM_MAS_PAUSE_MASK, 0xffffffffU);
	spm_write(spm, SPM_PCM_REG_DATA_INI, 0x0);
	spm_write(spm, SPM_CLK_CON, spm_read(spm, SPM_CLK_CON) & ~BIT(14));
	spm_write(spm, SPM_PCM_FLAGS, flags);
	spm_write(spm, SPM_PCM_RSV_CON, 0x0);
	spm_write(spm, SPM_CLK_CON, spm_read(spm, SPM_CLK_CON) | BIT(5));
	spm_write(spm, SPM_PCM_PWR_IO_EN, 0x81);
	con0 = spm_read(spm, SPM_PCM_CON0) & ~0x3U;
	spm_write(spm, SPM_PCM_CON0, con0 | SPM_PROJECT_CODE | 0x1);
	spm_write(spm, SPM_PCM_CON0, con0 | SPM_PROJECT_CODE | 0x0);

	/* Enter WFI (Mode 1) or PSCI cluster power-down (Mode 2) */
	if (flags & SPM_FLAG_CPU_PDN_DIS) {
		u32 axi = readl(spm->mcucfg_base + MCUCFG_MP0_AXI_CONFIG);

		writel(axi | 0x10, spm->mcucfg_base + MCUCFG_MP0_AXI_CONFIG);
		dsb(sy);
		isb();
		dsb(sy);
		wfi();
		writel(axi & ~0x10, spm->mcucfg_base + MCUCFG_MP0_AXI_CONFIG);
		ret = 0;
	} else {
		ret = mt8163_spm_enter_dormant(spm);
	}

	/* Capture wakeup status (__spm_get_wakeup_status) */
	spm->last_wake.assert_pc = spm_read(spm, SPM_PCM_REG_DATA_INI);
	spm->last_wake.r12 = spm_read(spm, SPM_PCM_REG12_DATA);
	spm->last_wake.raw_sta = spm_read(spm, SPM_SLEEP_ISR_RAW_STA);
	spm->last_wake.r13 = spm_read(spm, SPM_PCM_REG13_DATA);
	spm->last_wake.timer_out = spm_read(spm, SPM_PCM_TIMER_OUT);
	spm->last_wake.debug_flag = spm_read(spm, SPM_PCM_WDT_LATCH_0);
	spm->last_wake.event_reg = spm_read(spm, SPM_PCM_EVENT_REG_STA);
	spm->last_wake.isr = spm_read(spm, SPM_SLEEP_ISR_STATUS);
	spm->last_wake.fsm_sta = spm_read(spm, SPM_PCM_FSM_STA);
	spm->last_wake.dormant_ret = ret;
	spm->suspend_count++;

	/* Disable PCM WDT */
	spm_write(spm, SPM_PCM_CON1,
		  (spm_read(spm, SPM_PCM_CON1) & 0xf4e9feffU) | SPM_PROJECT_CODE);

	/* __spm_clean_after_wakeup */
	spm_write(spm, SPM_PCM_PWR_IO_EN, 0x0);
	spm_write(spm, SPM_SLEEP_CPU_WAKEUP_EVENT, 0x0);
	spm_write(spm, SPM_PCM_CON1,
		  (spm_read(spm, SPM_PCM_CON1) & 0xf4e9ffdfU) | SPM_PROJECT_CODE);
	spm_write(spm, SPM_SLEEP_WAKEUP_EVENT_MASK, 0xffffffffU);
	spm_write(spm, SPM_SLEEP_ISR_MASK,
		  spm_read(spm, SPM_SLEEP_ISR_MASK) | 0xff08);
	spm_write(spm, SPM_SLEEP_ISR_STATUS, 0x8);
	spm_write(spm, SPM_PCM_SW_INT_CLEAR, 0xff);

	pr_info("woke up: r12=0x%08x raw=0x%08x r13=0x%08x timer=%u dbg=0x%08x isr=0x%08x pc=0x%08x fsm=0x%08x dormant=%d\n",
		spm->last_wake.r12, spm->last_wake.raw_sta,
		spm->last_wake.r13, spm->last_wake.timer_out,
		spm->last_wake.debug_flag, spm->last_wake.isr,
		spm->last_wake.assert_pc, spm->last_wake.fsm_sta,
		spm->last_wake.dormant_ret);
	ret = 0;

restore_wdt:
	if (spm->wdt_base) {
		if (spm->pause_wdt)
			writel(WDT_MODE_KEY | (wdt_mode & 0xffff),
			       spm->wdt_base + WDT_MODE);
		writel(WDT_RESTART_KEY, spm->wdt_base + WDT_RESTART);
	}

	return ret;
}

static const struct platform_suspend_ops mt8163_spm_suspend_ops = {
	.valid = suspend_valid_only_mem,
	.begin = mt8163_spm_begin,
	.enter = mt8163_spm_enter,
	.end = mt8163_spm_end,
};

static int mt8163_spm_status_show(struct seq_file *s, void *unused)
{
	struct mt8163_spm *spm = s->private;

	seq_printf(s, "fw_loaded: %d (%u words @ %pad)\n",
		   spm->fw_loaded, spm->pcm_words, &spm->pcm_dma);
	seq_printf(s, "suspend_count: %llu\n", spm->suspend_count);
	seq_printf(s, "pcm_flags: 0x%08x\n", spm->pcm_flags);
	seq_printf(s, "wake_src: 0x%08x\n", spm->wake_src);
	seq_printf(s, "timer_sec: %u\n", spm->timer_sec);
	seq_printf(s, "pause_wdt: %u\n", spm->pause_wdt);
	seq_printf(s, "pwr_status: 0x%08x (2nd: 0x%08x)\n",
		   spm_read(spm, SPM_PWR_STATUS),
		   spm_read(spm, SPM_PWR_STATUS_2ND));
	seq_printf(s, "last_assert_pc: 0x%08x\n", spm->last_wake.assert_pc);
	seq_printf(s, "last_r12: 0x%08x\n", spm->last_wake.r12);
	seq_printf(s, "last_raw_sta: 0x%08x\n", spm->last_wake.raw_sta);
	seq_printf(s, "last_r13: 0x%08x\n", spm->last_wake.r13);
	seq_printf(s, "last_timer_out: %u\n", spm->last_wake.timer_out);
	seq_printf(s, "last_debug_flag: 0x%08x\n", spm->last_wake.debug_flag);
	seq_printf(s, "last_event_reg: 0x%08x\n", spm->last_wake.event_reg);
	seq_printf(s, "last_isr: 0x%08x\n", spm->last_wake.isr);
	seq_printf(s, "last_fsm_sta: 0x%08x\n", spm->last_wake.fsm_sta);
	seq_printf(s, "last_dormant_ret: %d\n", spm->last_wake.dormant_ret);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt8163_spm_status);

static irqreturn_t mt8163_spm_irq0_handler(int irq, void *dev_id)
{
	struct mt8163_spm *spm = dev_id;
	u32 isr = spm_read(spm, SPM_SLEEP_ISR_STATUS);

	spm_write(spm, SPM_SLEEP_ISR_MASK,
		  spm_read(spm, SPM_SLEEP_ISR_MASK) | 0xff08);
	spm_write(spm, SPM_SLEEP_ISR_STATUS, isr);
	spm_write(spm, SPM_PCM_SW_INT_CLEAR, 0x1);
	return IRQ_HANDLED;
}

static int mt8163_spm_probe(struct platform_device *pdev)
{
	struct mt8163_spm *spm;
	int ret;

	spm = devm_kzalloc(&pdev->dev, sizeof(*spm), GFP_KERNEL);
	if (!spm)
		return -ENOMEM;

	spm->pdev = pdev;
	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		dev_warn(&pdev->dev, "dma_coerce_mask failed (%d)\n", ret);

	if (platform_get_resource(pdev, IORESOURCE_MEM, 0)) {
		spm->base = devm_platform_ioremap_resource(pdev, 0);
		if (IS_ERR(spm->base))
			return PTR_ERR(spm->base);
	} else {
		struct resource res;

		ret = of_address_to_resource(pdev->dev.of_node->parent, 0, &res);
		if (ret)
			return ret;
		spm->base = devm_ioremap(&pdev->dev, res.start,
					 resource_size(&res));
		if (!spm->base)
			return -ENOMEM;
	}

	spm->topckgen_base = devm_ioremap(&pdev->dev, MT8163_TOPCKGEN_BASE,
					  MT8163_TOPCKGEN_SIZE);
	spm->infracfg_base = devm_ioremap(&pdev->dev, MT8163_INFRACFG_BASE,
					  MT8163_INFRACFG_SIZE);
	spm->dramc_base = devm_ioremap(&pdev->dev, MT8163_DRAMC_AO_BASE,
				       MT8163_DRAMC_AO_SIZE);
	spm->wdt_base = devm_ioremap(&pdev->dev, MT8163_TOPRGU_BASE,
				     MT8163_TOPRGU_SIZE);
	spm->pwrap_base = devm_ioremap(&pdev->dev, MT8163_PWRAP_BASE,
				       MT8163_PWRAP_SIZE);
	spm->mcucfg_base = devm_ioremap(&pdev->dev, MT8163_MCUCFG_BASE,
					MT8163_MCUCFG_SIZE);
	if (!spm->mcucfg_base)
		return -ENOMEM;

	/*
	 * PCM suspend microcode accesses SCP/MD32 (0x10059034 / 0x100598xx).
	 * Gate scp_sel (mpll) on only around deep suspend via begin/end.
	 */
	spm->scp_clk = devm_clk_get_optional(&pdev->dev, "scp");
	if (IS_ERR(spm->scp_clk))
		return dev_err_probe(&pdev->dev, PTR_ERR(spm->scp_clk),
				     "failed to get scp clock\n");

	spm->pcm_flags = SPM_FLAG_DEFAULT;
	spm->wake_src = SPM_WAKE_SRC_DEFAULT;
	spm->timer_sec = 5400;
	spm->pause_wdt = 1;

	ret = mt8163_spm_hw_init(spm);
	if (ret)
		return ret;

	mt8163_dcm_enable(spm);

	spm->irq = platform_get_irq(pdev, 0);
	if (spm->irq > 0) {
		ret = devm_request_irq(&pdev->dev, spm->irq,
				       mt8163_spm_irq0_handler,
				       IRQF_NO_SUSPEND | IRQF_TRIGGER_LOW,
				       "mt8163-spm", spm);
		if (ret)
			dev_warn(&pdev->dev, "failed to request SPM irq %d (%d)\n",
				 spm->irq, ret);
	}

	g_spm = spm;
	suspend_set_ops(&mt8163_spm_suspend_ops);

	spm->dbg_dir = debugfs_create_dir("mt8163_spm", NULL);
	if (!IS_ERR_OR_NULL(spm->dbg_dir)) {
		debugfs_create_x32("pcm_flags", 0644, spm->dbg_dir,
				   &spm->pcm_flags);
		debugfs_create_x32("wake_src", 0644, spm->dbg_dir,
				   &spm->wake_src);
		debugfs_create_u32("timer_sec", 0644, spm->dbg_dir,
				   &spm->timer_sec);
		debugfs_create_u32("pause_wdt", 0644, spm->dbg_dir,
				   &spm->pause_wdt);
		debugfs_create_file("status", 0444, spm->dbg_dir, spm,
				    &mt8163_spm_status_fops);
	}

	dev_info(&pdev->dev, "registered MT8163 SPM deep suspend ops (irq=%d)\n",
		 spm->irq);
	return 0;
}

static const struct of_device_id mt8163_spm_of_match[] = {
	{ .compatible = "mediatek,mt8163-spm" },
	{ /* sentinel */ }
};

static struct platform_driver mt8163_spm_driver = {
	.probe = mt8163_spm_probe,
	.driver = {
		.name = "mt8163-spm",
		.of_match_table = mt8163_spm_of_match,
	},
};
builtin_platform_driver(mt8163_spm_driver);
