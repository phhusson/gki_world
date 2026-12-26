// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT8163 INFRACFG peripheral clock gates driver (Linux 6.18).
 */

#include <dt-bindings/clock/mt8163-clk.h>
#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs infra0_cg_regs = {
	.set_ofs = 0x0080,
	.clr_ofs = 0x0084,
	.sta_ofs = 0x0090,
};

static const struct mtk_gate_regs infra1_cg_regs = {
	.set_ofs = 0x0088,
	.clr_ofs = 0x008c,
	.sta_ofs = 0x0094,
};

#define GATE_ICG0(_id, _name, _parent, _shift) \
	GATE_MTK(_id, _name, _parent, &infra0_cg_regs, _shift, &mtk_clk_gate_ops_setclr)

#define GATE_ICG0_FLAGS(_id, _name, _parent, _shift, _flags) \
	GATE_MTK_FLAGS(_id, _name, _parent, &infra0_cg_regs, _shift, &mtk_clk_gate_ops_setclr, _flags)

#define GATE_ICG1(_id, _name, _parent, _shift) \
	GATE_MTK(_id, _name, _parent, &infra1_cg_regs, _shift, &mtk_clk_gate_ops_setclr)

#define GATE_ICG1_FLAGS(_id, _name, _parent, _shift, _flags) \
	GATE_MTK_FLAGS(_id, _name, _parent, &infra1_cg_regs, _shift, &mtk_clk_gate_ops_setclr, _flags)

static const struct mtk_gate infra_clks[] = {
	/* INFRA0 */
	GATE_ICG0_FLAGS(CLK_INFRA_PMIC_TMR, "infra_pmic_tmr", "clk26m", 0, CLK_IS_CRITICAL),
	GATE_ICG0_FLAGS(CLK_INFRA_PMIC_AP, "infra_pmic_ap", "clk26m", 1, CLK_IS_CRITICAL),
	GATE_ICG0(CLK_INFRA_PMIC_MD, "infra_pmic_md", "clk26m", 2),
	GATE_ICG0(CLK_INFRA_PMIC_CONN, "infra_pmic_conn", "clk26m", 3),
	GATE_ICG0_FLAGS(CLK_INFRA_SCPSYS, "infra_scpsys", "clk26m", 4, CLK_IS_CRITICAL),
	GATE_ICG0(CLK_INFRA_SEJ, "infra_sej", "clk26m", 5),
	GATE_ICG0_FLAGS(CLK_INFRA_APXGPT, "infra_apxgpt", "clk26m", 6, CLK_IS_CRITICAL),
	GATE_ICG0(CLK_INFRA_USB, "infra_usb", "clk26m", 7),
	GATE_ICG0(CLK_INFRA_ICUSB, "infra_icusb", "clk26m", 8),
	GATE_ICG0(CLK_INFRA_GCE, "infra_gce", "clk26m", 9),
	GATE_ICG0(CLK_INFRA_THERM, "infra_therm", "clk26m", 10),
	GATE_ICG0(CLK_INFRA_I2C0, "infra_i2c0", "clk26m", 11),
	GATE_ICG0(CLK_INFRA_I2C1, "infra_i2c1", "clk26m", 12),
	GATE_ICG0(CLK_INFRA_I2C2, "infra_i2c2", "clk26m", 13),
	GATE_ICG0(CLK_INFRA_PWM_HCLK, "infra_pwm_hclk", "clk26m", 15),
	GATE_ICG0(CLK_INFRA_PWM1, "infra_pwm1", "clk26m", 16),
	GATE_ICG0(CLK_INFRA_PWM2, "infra_pwm2", "clk26m", 17),
	GATE_ICG0(CLK_INFRA_PWM3, "infra_pwm3", "clk26m", 18),
	GATE_ICG0(CLK_INFRA_PWM, "infra_pwm", "clk26m", 21),
	GATE_ICG0(CLK_INFRA_UART0, "infra_uart0", "clk26m", 22),
	GATE_ICG0(CLK_INFRA_UART1, "infra_uart1", "clk26m", 23),
	GATE_ICG0(CLK_INFRA_UART2, "infra_uart2", "clk26m", 24),
	GATE_ICG0(CLK_INFRA_UART3, "infra_uart3", "clk26m", 25),
	GATE_ICG0(CLK_INFRA_USB_MCU, "infra_usb_mcu", "clk26m", 26),
	GATE_ICG0(CLK_INFRA_NFI_ECC_66M, "infra_nfi_ecc66", "clk26m", 27),
	GATE_ICG0(CLK_INFRA_NFI_66M, "infra_nfi_66m", "clk26m", 28),
	GATE_ICG0(CLK_INFRA_BTIF, "infra_btif", "clk26m", 31),
	/* INFRA1 */
	GATE_ICG1(CLK_INFRA_SPI, "infra_spi", "clk26m", 1),
	GATE_ICG1(CLK_INFRA_MSDC3, "infra_msdc3", "clk26m", 2),
	GATE_ICG1(CLK_INFRA_MSDC1, "infra_msdc1", "clk26m", 4),
	GATE_ICG1(CLK_INFRA_MSDC2, "infra_msdc2", "clk26m", 5),
	GATE_ICG1(CLK_INFRA_MSDC0, "infra_msdc0", "clk26m", 6),
	GATE_ICG1(CLK_INFRA_GCPU, "infra_gcpu", "clk26m", 8),
	GATE_ICG1(CLK_INFRA_AUXADC, "infra_auxadc", "clk26m", 10),
	GATE_ICG1(CLK_INFRA_CPUM, "infra_cpum", "clk26m", 11),
	GATE_ICG1(CLK_INFRA_IRRX, "infra_irrx", "clk26m", 12),
	GATE_ICG1(CLK_INFRA_UFO, "infra_ufo", "clk26m", 13),
	GATE_ICG1(CLK_INFRA_CEC, "infra_cec", "clk26m", 14),
	GATE_ICG1(CLK_INFRA_CEC_26M, "infra_cec_26m", "clk26m", 15),
	GATE_ICG1(CLK_INFRA_NFI_BCLK, "infra_nfi_bclk", "clk26m", 16),
	GATE_ICG1(CLK_INFRA_NFI_ECC, "infra_nfi_ecc", "clk26m", 17),
	GATE_ICG1(CLK_INFRA_AP_DMA, "infra_ap_dma", "clk26m", 18),
	GATE_ICG1_FLAGS(CLK_INFRA_XIU, "infra_xiu", "clk26m", 19, CLK_IS_CRITICAL),
	GATE_ICG1_FLAGS(CLK_INFRA_DEVICE_APC, "infra_devapc", "clk26m", 20, CLK_IS_CRITICAL),
	GATE_ICG1_FLAGS(CLK_INFRA_XIU2AHB, "infra_xiu2ahb", "clk26m", 21, CLK_IS_CRITICAL),
	GATE_ICG1_FLAGS(CLK_INFRA_L2C_SRAM, "infra_l2c_sram", "clk26m", 22, CLK_IS_CRITICAL),
	GATE_ICG1(CLK_INFRA_ETH_50M, "infra_eth_50m", "clk26m", 23),
	GATE_ICG1(CLK_INFRA_DEBUGSYS, "infra_debugsys", "clk26m", 24),
	GATE_ICG1(CLK_INFRA_AUDIO, "infra_audio", "clk26m", 25),
	GATE_ICG1(CLK_INFRA_ETH_25M, "infra_eth_25m", "clk26m", 26),
	GATE_ICG1(CLK_INFRA_NFI, "infra_nfi", "clk26m", 27),
	GATE_ICG1(CLK_INFRA_ONFI, "infra_onfi", "clk26m", 28),
	GATE_ICG1(CLK_INFRA_SNFI, "infra_snfi", "clk26m", 29),
	GATE_ICG1(CLK_INFRA_ETH, "infra_eth", "clk26m", 30),
	GATE_ICG1_FLAGS(CLK_INFRA_DRAMC_F26M, "infra_dramc_26m", "clk26m", 31, CLK_IS_CRITICAL),
};

static const struct mtk_clk_desc infra_desc = {
	.clks = infra_clks,
	.num_clks = ARRAY_SIZE(infra_clks),
};

static const struct of_device_id of_match_clk_mt8163_infracfg[] = {
	{ .compatible = "mediatek,mt8163-infracfg", .data = &infra_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt8163_infracfg);

static struct platform_driver clk_mt8163_infracfg_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt8163-infracfg",
		.of_match_table = of_match_clk_mt8163_infracfg,
	},
};
builtin_platform_driver(clk_mt8163_infracfg_drv);

MODULE_DESCRIPTION("MediaTek MT8163 infracfg clock gates driver");
MODULE_LICENSE("GPL");
