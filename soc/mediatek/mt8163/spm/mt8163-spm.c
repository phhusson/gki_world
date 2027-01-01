// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT8163 System Power Manager (SPM) suspend-to-RAM ("deep"),
 * Deep Idle ("dpidle"), and Screen-On Deep Idle ("SODI") cpuidle driver.
 *
 * Drives the MT8163 SPM PCM sequencer (0x10006000) with:
 *  - Stock suspend microcode ("mt8163_spm_suspend.bin") for full S3 deep
 *    suspend via ATF PSCI CPU_SUSPEND(0x02010000) and active unfrozen
 *    Deep Idle (LPDDR3 Self-Refresh + PLL gating in WFI mode)
 *  - Stock SODI microcode ("mt8163_spm_sodi.bin") for Screen-On Deep Idle
 *    in WFI mode when display is active and CPU1-3 + non-display masters are
 *    idle (PMIC wrap phase 2, unmasked DISP_REQ handshake)
 *  - Hardware DCM and DRAMC/DDRPHY dynamic clock gating (mt_dcm_init)
 */

#define pr_fmt(fmt) "mt8163-spm: " fmt

#include <linux/clk.h>
#include <linux/cpuhotplug.h>
#include <linux/cpuidle.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/psci.h>
#include <linux/seq_file.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#include <asm/barrier.h>
#include <asm/cpuidle.h>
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
#define MT8163_GICD_BASE		0x10221000UL
#define MT8163_GICD_SIZE		0x1000UL
#define MT8163_UART0_BASE		0x11002000UL
#define MT8163_UART0_SIZE		0x1000UL

/* Hardware DCM & clock-gate status register offsets */
#define TOPCKGEN_CLK_CFG_0		0x040
#define INFRA_TOP_DCMCTL		0x010
#define INFRA_BUS_DCM_CTRL		0x070
#define PERI_BUS_DCM_CTRL		0x074
#define MEM_DCM_CTRL			0x078
#define DFS_MEM_DCM_CTRL		0x07c
#define INFRA_CG0_STA			0x090
#define INFRA_CG1_STA			0x094
#define DRAMC_PD_CTRL			0x1dc
#define DRAMC_CLKCTRL			0x828

/* Active-low INFRA CG masks that must be gated (bit == 1) before dpidle */
#define INFRA_CG0_DPIDLE_MASK		(BIT(7) | BIT(11) | BIT(12) | BIT(13) | BIT(26))
#define INFRA_CG1_DPIDLE_MASK		(BIT(1) | BIT(2) | BIT(4) | BIT(6) | BIT(25))

/* GIC Distributor offsets */
#define GICD_ISENABLER			0x100
#define GICD_ICENABLER			0x180
#define GICD_ISPENDR			0x200
#define GICD_ITARGETSR			0x800
#define GICD_NUM_WORDS			9
#define SPM_IRQ0_INTID			195U
#define SPM_IRQ0_GICD_WORD		6 /* INTID 32 + 163 = 195 -> word 6, bit 3 */
#define SPM_IRQ0_GICD_BIT		BIT(3)
#define SPM_IRQ0_TARGET_OFF		(GICD_ITARGETSR + (SPM_IRQ0_INTID & ~3U))
#define SPM_IRQ0_TARGET_SHIFT		((SPM_IRQ0_INTID & 3U) * 8U)

/* UART0 sleep handshake registers */
#define UART_SLEEP_REQ			0x0b4
#define UART_SLEEP_ACK			0x0b8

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
#define SPM_CPU123_PWR_MASK		0x00001c00U /* bits 10..12: CA7_CPU1..3 */
/* DISP(3), MFG(4), ISP(5), VDEC(7), VENC(21), MFG_ASYNC(23), AUDIO(24) */
#define SPM_DPIDLE_SUBSYS_PWR_MASK	0x01a000b8U
#define SPM_DISP_PWR_BIT		BIT(3)
#define SPM_SODI_SUBSYS_PWR_MASK	(SPM_DPIDLE_SUBSYS_PWR_MASK & ~SPM_DISP_PWR_BIT)

/* PCM_FLAGS bits */
#define SPM_FLAG_CPU_PDN_DIS		BIT(0)
#define SPM_FLAG_INFRA_PDN_DIS		BIT(1)
#define SPM_FLAG_DDRPHY_PDN_DIS		BIT(2)
#define SPM_FLAG_DEFAULT		0x01000038U /* full S3 deep sleep */
#define SPM_DPIDLE_FLAGS_DEFAULT	(SPM_FLAG_DEFAULT | SPM_FLAG_CPU_PDN_DIS)
/*
 * Stock MT8163 SODI flags (spm_go_to_sodi with infra_gce off and
 * mempll_pwr_mode=0 so PCM skips MD32/SCP 0x100598xx handshakes) plus
 * CPU_PDN_DIS for WFI-mode entry:
 *   BIT(24) | BIT(13) | BIT(12) | BIT(9) | BIT(7) | BIT(0)
 */
#define SPM_SODI_FLAGS_DEFAULT		0x01003281U

/*
 * Default wakeup sources: PCM_TIMER(0), SPM_MERGE(1), KP(2), CONN2AP(5),
 * EINT/PMIC/RTC(6), CONN_WDT(7), MD32_SPM(10), USB_CD(14), USB_PDN(15),
 * ALL_MD32(28).
 */
#define SPM_WAKE_SRC_DEFAULT		0x1000c4e7U
/* Stock SODI wake_src (0x0150c4f6 & ~BIT(24)) | PCM_TIMER(0) */
#define SPM_SODI_WAKE_SRC_DEFAULT	0x0050c4f7U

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
#define MCUCFG_CPU_STANDBYWFI		0x064
#define MCUCFG_STANDBYWFI_SHIFT		24
#define MCUCFG_INTPOL_BASE		0x620
#define MCUCFG_INTPOL_REGS		8

/* PSCI cluster power-down state matching stock MT8163 ATF */
#define MT8163_PSCI_CLUSTER_PDN		0x02010000U

#define MT8163_SPM_FW_NAME		"mt8163_spm_suspend.bin"
#define MT8163_SPM_SODI_FW_NAME		"mt8163_spm_sodi.bin"
#define MT8163_SPM_FW_MAX_BYTES		8192

/* Arch timer runs at 13 MHz on MT8163 */
#define MT8163_ARCH_TIMER_HZ		13000000ULL
#define MT8163_DPIDLE_MIN_US		3000U
#define MT8163_DPIDLE_MARGIN_US		500U
#define MT8163_DPIDLE_MAX_MS		10000U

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
	void __iomem *gicd_base;
	void __iomem *uart0_base;

	struct mutex scp_lock;
	struct clk *scp_clk;
	bool suspend_scp_held;
	bool dpidle_scp_held;
	bool dpidle_ready;
	int irq;

	void *pcm_buf;
	dma_addr_t pcm_dma;
	u32 pcm_words;
	bool fw_loaded;

	void *sodi_buf;
	dma_addr_t sodi_dma;
	u32 sodi_words;
	bool sodi_fw_loaded;
	bool sodi_fw_missing;

	u32 pcm_flags;
	u32 wake_src;
	u32 timer_sec;
	u32 pause_wdt;

	u32 dpidle_enable;
	u32 dpidle_flags;
	u32 dpidle_wake_src;
	u64 dpidle_count;
	u64 dpidle_total_ticks;
	struct mt8163_spm_wake_status last_dpidle;

	u32 sodi_enable;
	u32 sodi_flags;
	u32 sodi_wake_src;
	u64 sodi_count;
	u64 sodi_total_ticks;
	struct mt8163_spm_wake_status last_sodi;

	raw_spinlock_t idle_lock;
	u32 idle_mask;
	u64 next_cval[4];
	u64 dpidle_wfi_abort;
	u64 dpidle_gic_abort;
	u32 prep_retries;

	struct delayed_work dpidle_prep_work;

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

static void mt8163_spm_load_pwrap_phase(struct mt8163_spm *spm, bool is_sodi)
{
	/* Stock MT8163 PMIC_WRAP_PHASE_SUSPEND/DEEPIDLE (phase 1) */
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
	/* Stock MT8163 PMIC_WRAP_PHASE_SODI (phase 2) */
	static const u32 phase2[8][2] = {
		{ 0x04b0, 0x0002 },
		{ 0x04b0, 0x0000 },
		{ 0x04fc, 0x0002 },
		{ 0x04fc, 0x0000 },
		{ 0x0220, 0x0048 },
		{ 0x0220, 0x0038 },
		{ 0x0a62, 0x0100 },
		{ 0x0a62, 0x0000 },
	};
	const u32 (*tbl)[2] = is_sodi ? phase2 : phase1;
	int i;

	if (!spm->pwrap_base)
		return;

	for (i = 0; i < 8; i++) {
		writel(tbl[i][0], spm->pwrap_base + PWRAP_DVFS_ADR0 + i * 8);
		writel(tbl[i][1], spm->pwrap_base + PWRAP_DVFS_WDATA0 + i * 8);
	}
	wmb();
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

static int mt8163_spm_load_fw_buf_locked(struct mt8163_spm *spm,
					 const char *name,
					 void **buf, dma_addr_t *dma,
					 u32 *words, bool *loaded,
					 bool quiet)
{
	const struct firmware *fw;
	int ret;

	if (*loaded)
		return 0;

	ret = quiet ? firmware_request_nowarn(&fw, name, &spm->pdev->dev) :
		      request_firmware(&fw, name, &spm->pdev->dev);
	if (ret) {
		if (!quiet)
			pr_err("failed to load %s (%d)\n", name, ret);
		return ret;
	}

	if (fw->size == 0 || (fw->size % 4) != 0 ||
	    fw->size > MT8163_SPM_FW_MAX_BYTES) {
		pr_err("invalid firmware %s size %zu\n", name, fw->size);
		release_firmware(fw);
		return -EINVAL;
	}

	if (!*buf) {
		*buf = dma_alloc_coherent(&spm->pdev->dev,
					  MT8163_SPM_FW_MAX_BYTES,
					  dma, GFP_KERNEL);
		if (!*buf) {
			release_firmware(fw);
			return -ENOMEM;
		}
		if (*dma > U32_MAX) {
			pr_err("PCM DMA addr %pad exceeds 32-bit\n", dma);
			dma_free_coherent(&spm->pdev->dev,
					  MT8163_SPM_FW_MAX_BYTES,
					  *buf, *dma);
			*buf = NULL;
			release_firmware(fw);
			return -EOVERFLOW;
		}
	}

	memcpy(*buf, fw->data, fw->size);
	wmb();
	*words = fw->size / 4;
	WRITE_ONCE(*loaded, true);
	release_firmware(fw);

	pr_info("loaded %s (%u words @ dma %pad)\n", name, *words, dma);
	return 0;
}

static int mt8163_spm_load_firmware_locked(struct mt8163_spm *spm, bool quiet)
{
	return mt8163_spm_load_fw_buf_locked(spm, MT8163_SPM_FW_NAME,
					     &spm->pcm_buf, &spm->pcm_dma,
					     &spm->pcm_words, &spm->fw_loaded,
					     quiet);
}

static int mt8163_spm_load_sodi_firmware_locked(struct mt8163_spm *spm,
						bool quiet)
{
	int ret;

	if (spm->sodi_fw_loaded)
		return 0;
	if (spm->sodi_fw_missing)
		return -ENOENT;

	ret = mt8163_spm_load_fw_buf_locked(spm, MT8163_SPM_SODI_FW_NAME,
					    &spm->sodi_buf, &spm->sodi_dma,
					    &spm->sodi_words,
					    &spm->sodi_fw_loaded, quiet);
	if (ret == -ENOENT)
		spm->sodi_fw_missing = true;
	return ret;
}

static void mt8163_spm_program_pcm(struct mt8163_spm *spm, bool is_sodi,
				   u32 flags, u32 wake_src, u32 timer_val,
				   u32 wdt_margin_ticks, u32 wdt_mode_bits)
{
	dma_addr_t fw_dma = is_sodi ? spm->sodi_dma : spm->pcm_dma;
	u32 fw_words = is_sodi ? spm->sodi_words : spm->pcm_words;
	u32 con0, con1;
	int i;

	spm_write(spm, SPM_PCM_CON0, SPM_PROJECT_CODE | 0x0008);
	con1 = spm_read(spm, SPM_PCM_CON1) & 0x300;
	spm_write(spm, SPM_PCM_CON1, con1 | SPM_PROJECT_CODE | 0x5c48);

	/* __spm_kick_im_to_fetch */
	spm_write(spm, SPM_PCM_IM_PTR, lower_32_bits(fw_dma));
	spm_write(spm, SPM_PCM_IM_LEN, fw_words - 1);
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

	/* __spm_init_event_vector */
	if (is_sodi) {
		/* pcm_sodi_v00.04_mt8163_20151224 */
		spm_write(spm, SPM_PCM_EVENT_VECTOR0, 0x0090003e);
		spm_write(spm, SPM_PCM_EVENT_VECTOR1, 0x00ac003f);
		spm_write(spm, SPM_PCM_EVENT_VECTOR2, 0x0000003e);
		spm_write(spm, SPM_PCM_EVENT_VECTOR3, 0x003a003f);
	} else {
		/* pcm_suspend_v00.04_mt8163_20151222_v8 */
		spm_write(spm, SPM_PCM_EVENT_VECTOR0, 0x0000002b);
		spm_write(spm, SPM_PCM_EVENT_VECTOR1, 0x003b002c);
		spm_write(spm, SPM_PCM_EVENT_VECTOR2, 0x007f003e);
		spm_write(spm, SPM_PCM_EVENT_VECTOR3, 0x00c7003f);
	}
	spm_write(spm, SPM_PCM_EVENT_VECTOR4, 0x0);
	spm_write(spm, SPM_PCM_EVENT_VECTOR5, 0x0);
	spm_write(spm, SPM_PCM_EVENT_VECTOR6, 0x0);
	spm_write(spm, SPM_PCM_EVENT_VECTOR7, 0x0);

	/*
	 * __spm_set_power_control:
	 * SODI clears BIT(17) (disp_req_mask=1) so DISP_RDMA0's DDREN
	 * handshake directly drives SPM DRAM self-refresh entry/exit.
	 */
	spm_write(spm, SPM_AP_STANBY_CON,
		  (spm_read(spm, SPM_AP_STANBY_CON) & BIT(25)) |
		  (is_sodi ? 0x00a10010U : 0x00a30010U));
	spm_write(spm, SPM_PCM_SRC_REQ, 0x0);
	spm_write(spm, SPM_SLEEP_TWAM_CON, 0x1f);
	for (i = 0; i < 8; i++)
		spm_write(spm, SPM_SLEEP_WAKEUP_EVENT_EXT0 + i * 4, 0x1);

	/* __spm_set_wakeup_event */
	spm_write(spm, SPM_PCM_TIMER_VAL, timer_val);
	spm_write(spm, SPM_PCM_CON1,
		  spm_read(spm, SPM_PCM_CON1) | SPM_PROJECT_CODE | 0x0020);
	spm_write(spm, SPM_SLEEP_WAKEUP_EVENT_MASK, ~wake_src);
	spm_write(spm, SPM_SLEEP_ISR_MASK,
		  (spm_read(spm, SPM_SLEEP_ISR_MASK) & 0x4) | 0xfe00);

	/* Arm PCM WDT */
	con1 = spm_read(spm, SPM_PCM_CON1) & ~0x300U;
	spm_write(spm, SPM_PCM_CON1, con1 | SPM_PROJECT_CODE);
	spm_write(spm, SPM_PCM_WDT_TIMER_VAL, timer_val + wdt_margin_ticks);
	spm_write(spm, SPM_PCM_CON1, con1 | SPM_PROJECT_CODE | wdt_mode_bits);
	spm_write(spm, SPM_PCM_WDT_LATCH, 0x0);

	/* Clear any stale ISR before kicking PCM */
	spm_write(spm, SPM_SLEEP_ISR_STATUS, 0xff);
	spm_write(spm, SPM_PCM_SW_INT_CLEAR, 0xff);

	/* __spm_kick_pcm_to_run */
	spm_write(spm, SPM_PCM_MAS_PAUSE_MASK, 0xffffffffU);
	spm_write(spm, SPM_PCM_REG_DATA_INI, 0x0);
	spm_write(spm, SPM_CLK_CON, spm_read(spm, SPM_CLK_CON) & ~BIT(14));
	spm_write(spm, SPM_PCM_FLAGS, flags);
	spm_write(spm, SPM_PCM_RSV_CON, 0x0);
	if (is_sodi)
		spm_write(spm, SPM_CLK_CON, spm_read(spm, SPM_CLK_CON) & ~BIT(5));
	else
		spm_write(spm, SPM_CLK_CON, spm_read(spm, SPM_CLK_CON) | BIT(5));
	spm_write(spm, SPM_PCM_PWR_IO_EN, 0x81);
	con0 = spm_read(spm, SPM_PCM_CON0) & ~0x3U;
	spm_write(spm, SPM_PCM_CON0, con0 | SPM_PROJECT_CODE | 0x1);
	spm_write(spm, SPM_PCM_CON0, con0 | SPM_PROJECT_CODE | 0x0);
}

static void mt8163_spm_finish_pcm(struct mt8163_spm *spm,
				  struct mt8163_spm_wake_status *wake,
				  int dormant_ret)
{
	wake->assert_pc = spm_read(spm, SPM_PCM_REG_DATA_INI);
	wake->r12 = spm_read(spm, SPM_PCM_REG12_DATA);
	wake->raw_sta = spm_read(spm, SPM_SLEEP_ISR_RAW_STA);
	wake->r13 = spm_read(spm, SPM_PCM_REG13_DATA);
	wake->timer_out = spm_read(spm, SPM_PCM_TIMER_OUT);
	wake->debug_flag = spm_read(spm, SPM_PCM_WDT_LATCH_0);
	wake->event_reg = spm_read(spm, SPM_PCM_EVENT_REG_STA);
	wake->isr = spm_read(spm, SPM_SLEEP_ISR_STATUS);
	wake->fsm_sta = spm_read(spm, SPM_PCM_FSM_STA);
	wake->dormant_ret = dormant_ret;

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
}

static int mt8163_spm_enter_dormant(struct mt8163_spm *spm)
{
	u32 intpol[MCUCFG_INTPOL_REGS];
	u64 cntp_ctl, cntp_tval, cntv_ctl, cntv_tval;
	int i, ret;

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

	mutex_lock(&spm->scp_lock);
	ret = mt8163_spm_load_firmware_locked(spm, false);
	if (ret)
		goto out_unlock;

	if (spm->scp_clk && !spm->suspend_scp_held) {
		ret = clk_prepare_enable(spm->scp_clk);
		if (ret)
			goto out_unlock;
		spm->suspend_scp_held = true;
	}

out_unlock:
	mutex_unlock(&spm->scp_lock);
	return ret;
}

static void mt8163_spm_end(void)
{
	struct mt8163_spm *spm = g_spm;

	if (!spm)
		return;

	mt8163_dcm_enable(spm);

	mutex_lock(&spm->scp_lock);
	if (spm->suspend_scp_held) {
		clk_disable_unprepare(spm->scp_clk);
		spm->suspend_scp_held = false;
	}
	mutex_unlock(&spm->scp_lock);
}

static int mt8163_spm_enter(suspend_state_t state)
{
	struct mt8163_spm *spm = g_spm;
	u32 pwr, pwr2, timer_val, wdt_mode = 0;
	u32 flags = spm->pcm_flags;
	int ret = 0;

	if (state != PM_SUSPEND_MEM)
		return -EINVAL;

	if (!READ_ONCE(spm->fw_loaded))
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

	mt8163_spm_load_pwrap_phase(spm, false);
	spm_write(spm, SPM_POWERON_CONFIG_EN, SPM_PROJECT_CODE | 0x1);
	spm_write(spm, SPM_CLK_SETTLE, 0x80);

	ret = mt8163_spm_reset_pcm(spm);
	if (ret)
		goto restore_wdt;

	timer_val = spm->timer_sec ? spm->timer_sec * 32768U : 0x0a8c0000U;
	mt8163_spm_program_pcm(spm, false, flags, spm->wake_src, timer_val,
			       0xf0000U, 0x100U);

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

	mt8163_spm_finish_pcm(spm, &spm->last_wake, ret);
	spm->suspend_count++;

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

#ifdef CONFIG_CPU_IDLE
static void mt8163_spm_noop(void *info)
{
}

static void mt8163_spm_dpidle_prep_work(struct work_struct *work)
{
	struct mt8163_spm *spm =
		container_of(work, struct mt8163_spm, dpidle_prep_work.work);
	bool want_dpidle = READ_ONCE(spm->dpidle_enable);
	bool want_sodi = READ_ONCE(spm->sodi_enable);
	bool want = want_dpidle || want_sodi;
	int ret;

	mutex_lock(&spm->scp_lock);
	if (want) {
		if (want_dpidle)
			mt8163_spm_load_firmware_locked(spm, true);
		if (want_sodi)
			mt8163_spm_load_sodi_firmware_locked(spm, true);
		if (!spm->fw_loaded && !spm->sodi_fw_loaded) {
			if (spm->prep_retries < 5) {
				spm->prep_retries++;
				spm->sodi_fw_missing = false;
				mod_delayed_work(system_wq,
						 &spm->dpidle_prep_work,
						 msecs_to_jiffies(2000));
			}
			goto out_unlock;
		}
		if (!spm->dpidle_scp_held) {
			if (spm->scp_clk) {
				ret = clk_prepare_enable(spm->scp_clk);
				if (ret)
					goto out_unlock;
			}
			spm->dpidle_scp_held = true;
		}
		WRITE_ONCE(spm->dpidle_ready, true);
	} else if (!want && spm->dpidle_scp_held) {
		WRITE_ONCE(spm->dpidle_ready, false);
		/* Ensure all CPUs have exited any in-flight dpidle before gating scp_clk */
		on_each_cpu(mt8163_spm_noop, NULL, 1);
		if (spm->scp_clk)
			clk_disable_unprepare(spm->scp_clk);
		spm->dpidle_scp_held = false;
	}
out_unlock:
	mutex_unlock(&spm->scp_lock);
}

static int mt8163_spm_cpu_online(unsigned int cpu)
{
	struct mt8163_spm *spm = g_spm;
	unsigned long flags;

	if (spm) {
		WRITE_ONCE(spm->dpidle_ready, false);
		raw_spin_lock_irqsave(&spm->idle_lock, flags);
		if (cpu < 4) {
			spm->idle_mask &= ~BIT(cpu);
			spm->next_cval[cpu] = U64_MAX;
		}
		raw_spin_unlock_irqrestore(&spm->idle_lock, flags);
		mod_delayed_work(system_wq, &spm->dpidle_prep_work,
				 msecs_to_jiffies(50));
	}
	return 0;
}

static int mt8163_spm_cpu_offline(unsigned int cpu)
{
	struct mt8163_spm *spm = g_spm;
	unsigned long flags;

	if (spm) {
		WRITE_ONCE(spm->dpidle_ready, false);
		raw_spin_lock_irqsave(&spm->idle_lock, flags);
		if (cpu < 4) {
			spm->idle_mask &= ~BIT(cpu);
			spm->next_cval[cpu] = U64_MAX;
		}
		raw_spin_unlock_irqrestore(&spm->idle_lock, flags);
		if (READ_ONCE(spm->dpidle_enable) || READ_ONCE(spm->sodi_enable))
			mod_delayed_work(system_wq, &spm->dpidle_prep_work,
					 msecs_to_jiffies(50));
	}
	return 0;
}

static bool mt8163_spm_infra_cg_idle(struct mt8163_spm *spm)
{
	u32 cg0, cg1;

	if (!spm->infracfg_base)
		return true;

	cg0 = readl(spm->infracfg_base + INFRA_CG0_STA);
	cg1 = readl(spm->infracfg_base + INFRA_CG1_STA);
	return (cg0 & INFRA_CG0_DPIDLE_MASK) == INFRA_CG0_DPIDLE_MASK &&
	       (cg1 & INFRA_CG1_DPIDLE_MASK) == INFRA_CG1_DPIDLE_MASK;
}

static bool mt8163_spm_dpidle_hw_idle(struct mt8163_spm *spm)
{
	u32 pwr, pwr2;

	pwr = spm_read(spm, SPM_PWR_STATUS);
	pwr2 = spm_read(spm, SPM_PWR_STATUS_2ND);
	if ((pwr & SPM_DPIDLE_SUBSYS_PWR_MASK) ||
	    (pwr2 & SPM_DPIDLE_SUBSYS_PWR_MASK))
		return false;

	return mt8163_spm_infra_cg_idle(spm);
}

static bool mt8163_spm_sodi_hw_idle(struct mt8163_spm *spm)
{
	u32 pwr, pwr2;

	pwr = spm_read(spm, SPM_PWR_STATUS);
	pwr2 = spm_read(spm, SPM_PWR_STATUS_2ND);
	if (!(pwr & SPM_DISP_PWR_BIT))
		return false;
	if ((pwr & SPM_SODI_SUBSYS_PWR_MASK) ||
	    (pwr2 & SPM_SODI_SUBSYS_PWR_MASK))
		return false;

	return mt8163_spm_infra_cg_idle(spm);
}

static u64 mt8163_spm_next_cval(u64 now)
{
	u64 ctl, min_ticks = U64_MAX;
	s32 tval;

	ctl = read_sysreg(cntv_ctl_el0);
	if ((ctl & 0x3) == 0x1) { /* enabled and unmasked */
		tval = (s32)read_sysreg(cntv_tval_el0);
		if (tval <= 0)
			return 0;
		min_ticks = min_t(u64, min_ticks, (u64)tval);
	}

	ctl = read_sysreg(cntp_ctl_el0);
	if ((ctl & 0x3) == 0x1) {
		tval = (s32)read_sysreg(cntp_tval_el0);
		if (tval <= 0)
			return 0;
		min_ticks = min_t(u64, min_ticks, (u64)tval);
	}

	if (min_ticks == U64_MAX)
		return U64_MAX;

	return now + min_ticks;
}

static int mt8163_spm_enter_wfi(struct cpuidle_device *dev,
				struct cpuidle_driver *drv, int index)
{
	cpu_do_idle();
	return index;
}

static int mt8163_spm_enter_dpidle(struct cpuidle_device *dev,
				   struct cpuidle_driver *drv, int index)
{
	struct mt8163_spm *spm = g_spm;
	unsigned int cpu = dev->cpu;
	u64 now, my_cval, min_cval, sleep_us, margin_us;
	u64 cntp_ctl, cntp_cval, cntv_ctl, cntv_cval;
	u32 gic_en[GICD_NUM_WORDS];
	u32 online_mask, others_mask, saved_target, new_target;
	u32 timer_val, axi, ppi_en, ppi_pend;
	bool uart_asleep = false, is_sodi = false, entered = false;
	int i;

	if (!spm || cpu >= 4 || !READ_ONCE(spm->dpidle_ready)) {
		cpu_do_idle();
		return 0;
	}

	/* Bail early if this CPU has a pending SGI/PPI or expired timer */
	ppi_en = readl(spm->gicd_base + GICD_ISENABLER);
	ppi_pend = readl(spm->gicd_base + GICD_ISPENDR);
	if (ppi_en & ppi_pend) {
		cpu_do_idle();
		return 0;
	}

	now = read_sysreg(cntpct_el0);
	my_cval = mt8163_spm_next_cval(now);
	if (my_cval == 0) {
		cpu_do_idle();
		return 0;
	}

	raw_spin_lock(&spm->idle_lock);
	spm->next_cval[cpu] = my_cval;
	spm->idle_mask |= BIT(cpu);

	online_mask = cpumask_bits(cpu_online_mask)[0] & 0xfU;
	if (!READ_ONCE(spm->dpidle_ready) ||
	    (spm->idle_mask & online_mask) != online_mask) {
		raw_spin_unlock(&spm->idle_lock);
		cpu_do_idle();
		goto out_clear_idle;
	}

	if (READ_ONCE(spm->dpidle_enable) && READ_ONCE(spm->fw_loaded) &&
	    mt8163_spm_dpidle_hw_idle(spm)) {
		is_sodi = false;
	} else if (READ_ONCE(spm->sodi_enable) &&
		   READ_ONCE(spm->sodi_fw_loaded) &&
		   mt8163_spm_sodi_hw_idle(spm)) {
		is_sodi = true;
	} else {
		raw_spin_unlock(&spm->idle_lock);
		cpu_do_idle();
		goto out_clear_idle;
	}

	/* Find earliest arch_timer deadline across all online CPUs */
	now = read_sysreg(cntpct_el0);
	min_cval = U64_MAX;
	for (i = 0; i < 4; i++) {
		if (online_mask & BIT(i))
			min_cval = min(min_cval, spm->next_cval[i]);
	}
	if (min_cval == U64_MAX) {
		sleep_us = MT8163_DPIDLE_MAX_MS * 1000ULL;
	} else if (min_cval <= now) {
		sleep_us = 0;
	} else {
		sleep_us = div_u64((min_cval - now) * 1000000ULL,
				   MT8163_ARCH_TIMER_HZ);
	}

	others_mask = online_mask & ~BIT(cpu);
	margin_us = others_mask ?
		max_t(u64, 1000ULL, sleep_us / 100ULL) :
		MT8163_DPIDLE_MARGIN_US;

	if (sleep_us < MT8163_DPIDLE_MIN_US || sleep_us <= margin_us) {
		raw_spin_unlock(&spm->idle_lock);
		cpu_do_idle();
		goto out_clear_idle;
	}
	sleep_us = min_t(u64, sleep_us - margin_us,
			 MT8163_DPIDLE_MAX_MS * 1000ULL);
	timer_val = max_t(u32, (u32)div_u64(sleep_us * 32768ULL, 1000000U), 32U);

	/* Abort early if any enabled GIC IRQ is already pending */
	for (i = 0; i < GICD_NUM_WORDS; i++) {
		u32 en = readl(spm->gicd_base + GICD_ISENABLER + i * 4);
		u32 pend = readl(spm->gicd_base + GICD_ISPENDR + i * 4);

		if (en & pend) {
			spm->dpidle_gic_abort++;
			raw_spin_unlock(&spm->idle_lock);
			cpu_do_idle();
			goto out_clear_idle;
		}
		gic_en[i] = en;
	}

	/*
	 * Mask all GIC interrupts (this CPU's SGIs/PPIs and all shared SPIs)
	 * before checking peer STANDBYWFI so no SPI can wake a peer while
	 * DRAM is in Self-Refresh.
	 */
	for (i = 0; i < GICD_NUM_WORDS; i++)
		writel(0xffffffffU, spm->gicd_base + GICD_ICENABLER + i * 4);
	dsb(sy);
	isb();

	for (i = 0; i < GICD_NUM_WORDS; i++) {
		if (gic_en[i] & readl(spm->gicd_base + GICD_ISPENDR + i * 4)) {
			spm->dpidle_gic_abort++;
			goto abort_restore_gic;
		}
	}

	/* Confirm all other online CPUs are physically parked in WFI */
	if (others_mask) {
		bool peers_wfi = false;

		for (i = 0; i < 40; i++) {
			u32 st = readl(spm->mcucfg_base + MCUCFG_CPU_STANDBYWFI) >>
				 MCUCFG_STANDBYWFI_SHIFT;

			if ((st & others_mask) == others_mask) {
				peers_wfi = true;
				break;
			}
			udelay(1);
		}
		if (!peers_wfi) {
			spm->dpidle_wfi_abort++;
			goto abort_restore_gic;
		}
	}

	/* Request UART0 idle handshake; abort if TX is busy */
	if (spm->uart0_base) {
		writel(readl(spm->uart0_base + UART_SLEEP_REQ) | BIT(0),
		       spm->uart0_base + UART_SLEEP_REQ);
		dsb(sy);
		for (i = 0; i < 50; i++) {
			if (readl(spm->uart0_base + UART_SLEEP_ACK) & BIT(0)) {
				uart_asleep = true;
				break;
			}
			udelay(1);
		}
		if (!uart_asleep) {
			writel(readl(spm->uart0_base + UART_SLEEP_REQ) & ~BIT(0),
			       spm->uart0_base + UART_SLEEP_REQ);
			goto abort_restore_gic;
		}
	}

	mt8163_spm_load_pwrap_phase(spm, is_sodi);
	spm_write(spm, SPM_POWERON_CONFIG_EN, SPM_PROJECT_CODE | 0x1);
	spm_write(spm, SPM_CLK_SETTLE, 0x80);

	if (mt8163_spm_reset_pcm(spm))
		goto abort_restore_uart;

	if (others_mask) {
		u32 st = readl(spm->mcucfg_base + MCUCFG_CPU_STANDBYWFI) >>
			 MCUCFG_STANDBYWFI_SHIFT;

		if ((st & others_mask) != others_mask) {
			spm->dpidle_wfi_abort++;
			goto abort_restore_uart;
		}
	}

	/* Route SPM_IRQ0 (INTID 195) exclusively to this CPU and unmask it */
	saved_target = readl(spm->gicd_base + SPM_IRQ0_TARGET_OFF);
	new_target = (saved_target & ~(0xffU << SPM_IRQ0_TARGET_SHIFT)) |
		     (BIT(cpu) << SPM_IRQ0_TARGET_SHIFT);
	writel(new_target, spm->gicd_base + SPM_IRQ0_TARGET_OFF);
	writel(SPM_IRQ0_GICD_BIT,
	       spm->gicd_base + GICD_ISENABLER + SPM_IRQ0_GICD_WORD * 4);
	dsb(sy);
	isb();

	mt8163_spm_program_pcm(spm, is_sodi,
			       is_sodi ? spm->sodi_flags : spm->dpidle_flags,
			       is_sodi ? spm->sodi_wake_src : spm->dpidle_wake_src,
			       timer_val, 2U * 32768U,
			       0x100U);

	/* Pause this CPU's arch timer compare across WFI; preserve exact CVAL */
	cntp_ctl = read_sysreg(cntp_ctl_el0);
	cntp_cval = read_sysreg(cntp_cval_el0);
	cntv_ctl = read_sysreg(cntv_ctl_el0);
	cntv_cval = read_sysreg(cntv_cval_el0);
	write_sysreg(0, cntp_ctl_el0);
	write_sysreg(0, cntv_ctl_el0);
	isb();

	axi = readl(spm->mcucfg_base + MCUCFG_MP0_AXI_CONFIG);
	writel(axi | 0x10, spm->mcucfg_base + MCUCFG_MP0_AXI_CONFIG);
	dsb(sy);
	isb();
	dsb(sy);
	wfi();
	writel(axi & ~0x10, spm->mcucfg_base + MCUCFG_MP0_AXI_CONFIG);
	dsb(sy);

	write_sysreg(cntp_cval, cntp_cval_el0);
	write_sysreg(cntp_ctl, cntp_ctl_el0);
	write_sysreg(cntv_cval, cntv_cval_el0);
	write_sysreg(cntv_ctl, cntv_ctl_el0);
	isb();

	if (is_sodi) {
		mt8163_spm_finish_pcm(spm, &spm->last_sodi, 0);
		spm->sodi_count++;
		spm->sodi_total_ticks += spm->last_sodi.timer_out;
	} else {
		mt8163_spm_finish_pcm(spm, &spm->last_dpidle, 0);
		spm->dpidle_count++;
		spm->dpidle_total_ticks += spm->last_dpidle.timer_out;
	}

	writel(SPM_IRQ0_GICD_BIT,
	       spm->gicd_base + GICD_ICENABLER + SPM_IRQ0_GICD_WORD * 4);
	writel(saved_target, spm->gicd_base + SPM_IRQ0_TARGET_OFF);

	if (uart_asleep) {
		writel(readl(spm->uart0_base + UART_SLEEP_REQ) & ~BIT(0),
		       spm->uart0_base + UART_SLEEP_REQ);
		dsb(sy);
	}

	mt8163_dcm_enable(spm);

	for (i = 0; i < GICD_NUM_WORDS; i++)
		writel(gic_en[i], spm->gicd_base + GICD_ISENABLER + i * 4);
	dsb(sy);

	entered = true;
	goto out_unlock;

abort_restore_uart:
	if (uart_asleep) {
		writel(readl(spm->uart0_base + UART_SLEEP_REQ) & ~BIT(0),
		       spm->uart0_base + UART_SLEEP_REQ);
		dsb(sy);
	}
abort_restore_gic:
	for (i = 0; i < GICD_NUM_WORDS; i++)
		writel(gic_en[i], spm->gicd_base + GICD_ISENABLER + i * 4);
	dsb(sy);
	raw_spin_unlock(&spm->idle_lock);
	cpu_do_idle();
	goto out_clear_idle;

out_clear_idle:
	raw_spin_lock(&spm->idle_lock);
out_unlock:
	spm->idle_mask &= ~BIT(cpu);
	spm->next_cval[cpu] = U64_MAX;
	raw_spin_unlock(&spm->idle_lock);
	return entered ? index : 0;
}

static struct cpuidle_driver mt8163_spm_idle_driver = {
	.name = "mt8163_spm_idle",
	.owner = THIS_MODULE,
	.states = {
		{
			.name = "WFI",
			.desc = "ARM WFI",
			.exit_latency = 1,
			.target_residency = 1,
			.enter = mt8163_spm_enter_wfi,
		},
		{
			.name = "SPM-DPIDLE",
			.desc = "MT8163 SPM Deep Idle (SREF)",
			.exit_latency = 1000,
			.target_residency = 5000,
			.enter = mt8163_spm_enter_dpidle,
		},
	},
	.state_count = 2,
};

static int mt8163_spm_dpidle_enable_set(void *data, u64 val)
{
	struct mt8163_spm *spm = data;

	WRITE_ONCE(spm->dpidle_enable, val ? 1 : 0);
	mod_delayed_work(system_wq, &spm->dpidle_prep_work, 0);
	flush_delayed_work(&spm->dpidle_prep_work);
	return 0;
}

static int mt8163_spm_dpidle_enable_get(void *data, u64 *val)
{
	struct mt8163_spm *spm = data;

	*val = READ_ONCE(spm->dpidle_enable);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(mt8163_spm_dpidle_enable_fops,
			 mt8163_spm_dpidle_enable_get,
			 mt8163_spm_dpidle_enable_set, "%llu\n");

static int mt8163_spm_sodi_enable_set(void *data, u64 val)
{
	struct mt8163_spm *spm = data;

	if (val) {
		mutex_lock(&spm->scp_lock);
		spm->sodi_fw_missing = false;
		mutex_unlock(&spm->scp_lock);
	}
	WRITE_ONCE(spm->sodi_enable, val ? 1 : 0);
	mod_delayed_work(system_wq, &spm->dpidle_prep_work, 0);
	flush_delayed_work(&spm->dpidle_prep_work);
	return 0;
}

static int mt8163_spm_sodi_enable_get(void *data, u64 *val)
{
	struct mt8163_spm *spm = data;

	*val = READ_ONCE(spm->sodi_enable);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(mt8163_spm_sodi_enable_fops,
			 mt8163_spm_sodi_enable_get,
			 mt8163_spm_sodi_enable_set, "%llu\n");
#endif /* CONFIG_CPU_IDLE */

static int mt8163_spm_status_show(struct seq_file *s, void *unused)
{
	struct mt8163_spm *spm = s->private;

	seq_printf(s, "fw_loaded: %d (%u words @ %pad)\n",
		   READ_ONCE(spm->fw_loaded), spm->pcm_words, &spm->pcm_dma);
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
	seq_printf(s, "dpidle_enable: %u (ready=%d scp_held=%d)\n",
		   READ_ONCE(spm->dpidle_enable),
		   READ_ONCE(spm->dpidle_ready),
		   spm->dpidle_scp_held);
	seq_printf(s, "dpidle_count: %llu (total_ms=%llu wfi_abort=%llu gic_abort=%llu)\n",
		   spm->dpidle_count,
		   div_u64(spm->dpidle_total_ticks * 1000ULL, 32768U),
		   spm->dpidle_wfi_abort,
		   spm->dpidle_gic_abort);
	seq_printf(s, "dpidle_last_r12: 0x%08x (dbg=0x%08x timer=%u)\n",
		   spm->last_dpidle.r12,
		   spm->last_dpidle.debug_flag,
		   spm->last_dpidle.timer_out);
	seq_printf(s, "sodi_fw_loaded: %d (%u words @ %pad)\n",
		   READ_ONCE(spm->sodi_fw_loaded), spm->sodi_words,
		   &spm->sodi_dma);
	seq_printf(s, "sodi_enable: %u\n", READ_ONCE(spm->sodi_enable));
	seq_printf(s, "sodi_count: %llu (total_ms=%llu)\n",
		   spm->sodi_count,
		   div_u64(spm->sodi_total_ticks * 1000ULL, 32768U));
	seq_printf(s, "sodi_last_r12: 0x%08x (r13=0x%08x dbg=0x%08x timer=%u)\n",
		   spm->last_sodi.r12,
		   spm->last_sodi.r13,
		   spm->last_sodi.debug_flag,
		   spm->last_sodi.timer_out);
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
	mutex_init(&spm->scp_lock);
	raw_spin_lock_init(&spm->idle_lock);
	for (ret = 0; ret < 4; ret++)
		spm->next_cval[ret] = U64_MAX;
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
	spm->gicd_base = devm_ioremap(&pdev->dev, MT8163_GICD_BASE,
				      MT8163_GICD_SIZE);
	if (!spm->gicd_base)
		return -ENOMEM;
	spm->uart0_base = devm_ioremap(&pdev->dev, MT8163_UART0_BASE,
				       MT8163_UART0_SIZE);

	/*
	 * PCM microcode accesses SCP/MD32 (0x10059034 / 0x100598xx).
	 * Gate scp_sel (mpll) on only around deep suspend or single-CPU dpidle.
	 */
	spm->scp_clk = devm_clk_get_optional(&pdev->dev, "scp");
	if (IS_ERR(spm->scp_clk))
		return dev_err_probe(&pdev->dev, PTR_ERR(spm->scp_clk),
				     "failed to get scp clock\n");

	spm->pcm_flags = SPM_FLAG_DEFAULT;
	spm->wake_src = SPM_WAKE_SRC_DEFAULT;
	spm->timer_sec = 5400;
	spm->pause_wdt = 1;
	spm->dpidle_enable = 1;
	spm->dpidle_flags = SPM_DPIDLE_FLAGS_DEFAULT;
	spm->dpidle_wake_src = SPM_WAKE_SRC_DEFAULT;
	spm->sodi_enable = 1;
	spm->sodi_flags = SPM_SODI_FLAGS_DEFAULT;
	spm->sodi_wake_src = SPM_SODI_WAKE_SRC_DEFAULT;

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

#ifdef CONFIG_CPU_IDLE
	INIT_DELAYED_WORK(&spm->dpidle_prep_work, mt8163_spm_dpidle_prep_work);
	ret = cpuidle_register(&mt8163_spm_idle_driver, NULL);
	if (ret) {
		dev_warn(&pdev->dev, "failed to register cpuidle driver (%d)\n",
			 ret);
	} else {
		ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN,
						"soc/mt8163-spm:dpidle",
						mt8163_spm_cpu_online,
						mt8163_spm_cpu_offline);
		if (ret < 0)
			dev_warn(&pdev->dev, "cpuhp setup failed (%d)\n", ret);
		mod_delayed_work(system_wq, &spm->dpidle_prep_work,
				 msecs_to_jiffies(2000));
	}
#endif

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
#ifdef CONFIG_CPU_IDLE
		debugfs_create_file("dpidle_enable", 0644, spm->dbg_dir, spm,
				    &mt8163_spm_dpidle_enable_fops);
		debugfs_create_x32("dpidle_flags", 0644, spm->dbg_dir,
				   &spm->dpidle_flags);
		debugfs_create_x32("dpidle_wake_src", 0644, spm->dbg_dir,
				   &spm->dpidle_wake_src);
		debugfs_create_file("sodi_enable", 0644, spm->dbg_dir, spm,
				    &mt8163_spm_sodi_enable_fops);
		debugfs_create_x32("sodi_flags", 0644, spm->dbg_dir,
				   &spm->sodi_flags);
		debugfs_create_x32("sodi_wake_src", 0644, spm->dbg_dir,
				   &spm->sodi_wake_src);
#endif
		debugfs_create_file("status", 0444, spm->dbg_dir, spm,
				    &mt8163_spm_status_fops);
	}

	dev_info(&pdev->dev, "registered MT8163 SPM deep suspend and cpuidle dpidle/sodi ops (irq=%d)\n",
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
