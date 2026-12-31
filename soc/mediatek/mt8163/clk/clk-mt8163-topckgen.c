// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT8163 TOPCKGEN fixed factors and muxes driver (Linux 6.18).
 */

#include <dt-bindings/clock/mt8163-clk.h>
#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>

#include "clk-mtk.h"
#include "clk-mux.h"

static DEFINE_SPINLOCK(mt8163_top_clk_lock);

static const struct mtk_fixed_factor top_divs[] = {
	FACTOR(CLK_TOP_MAIN_H546M, "main_h546m", "mainpll", 1, 2),
	FACTOR(CLK_TOP_MAIN_H364M, "main_h364m", "mainpll", 1, 3),
	FACTOR(CLK_TOP_MAIN_H218P4M, "main_h218p4m", "mainpll", 1, 5),
	FACTOR(CLK_TOP_MAIN_H156M, "main_h156m", "mainpll", 1, 7),

	FACTOR(CLK_TOP_UNIV_624M, "univ_624m", "univpll", 1, 2),
	FACTOR(CLK_TOP_UNIV_416M, "univ_416m", "univpll", 1, 3),
	FACTOR(CLK_TOP_UNIV_249P6M, "univ_249p6m", "univpll", 1, 5),
	FACTOR(CLK_TOP_UNIV_178P3M, "univ_178p3m", "univpll", 1, 7),
	FACTOR(CLK_TOP_UNIV_48M, "univ_48m", "univpll", 1, 26),

	FACTOR(CLK_TOP_APLL1, "apll1_ck", "aud1pll", 1, 1),
	FACTOR(CLK_TOP_APLL2, "apll2_ck", "aud2pll", 1, 1),

	FACTOR(CLK_TOP_CLKRTC_INT, "clkrtc_int", "clk26m", 1, 793),

	FACTOR(CLK_TOP_LVDSPLL, "lvdspll_ck", "lvdspll", 1, 1),
	FACTOR(CLK_TOP_LVDSPLL_D2, "lvdspll_d2", "lvdspll", 1, 2),
	FACTOR(CLK_TOP_LVDSPLL_D4, "lvdspll_d4", "lvdspll", 1, 4),
	FACTOR(CLK_TOP_LVDSPLL_D8, "lvdspll_d8", "lvdspll", 1, 8),
	FACTOR(CLK_TOP_LVDSPLL_ETH, "lvdspll_eth_ck", "lvdspll", 1, 4),

	FACTOR(CLK_TOP_MMPLL, "mmpll_ck", "mmpll", 1, 1),
	FACTOR(CLK_TOP_MPLL_208M, "mpll_208m_ck", "mpll", 1, 1),

	FACTOR(CLK_TOP_MSDCPLL, "msdcpll_ck", "msdcpll", 1, 1),
	FACTOR(CLK_TOP_MSDCPLL_D2, "msdcpll_d2", "msdcpll", 1, 2),
	FACTOR(CLK_TOP_MSDCPLL_D4, "msdcpll_d4", "msdcpll", 1, 4),

	FACTOR(CLK_TOP_SYSPLL_D2, "syspll_d2", "main_h546m", 1, 1),
	FACTOR(CLK_TOP_SYSPLL_D2P5, "syspll_d2p5", "main_h218p4m", 2, 1),
	FACTOR(CLK_TOP_SYSPLL_D3, "syspll_d3", "main_h364m", 1, 1),
	FACTOR(CLK_TOP_SYSPLL_D5, "syspll_d5", "main_h218p4m", 1, 1),
	FACTOR(CLK_TOP_SYSPLL_D7, "syspll_d7", "main_h156m", 1, 1),
	FACTOR(CLK_TOP_SYSPLL1_D2, "syspll1_d2", "main_h546m", 1, 2),
	FACTOR(CLK_TOP_SYSPLL1_D4, "syspll1_d4", "main_h546m", 1, 4),
	FACTOR(CLK_TOP_SYSPLL1_D8, "syspll1_d8", "main_h546m", 1, 8),
	FACTOR(CLK_TOP_SYSPLL1_D16, "syspll1_d16", "main_h546m", 1, 16),
	FACTOR(CLK_TOP_SYSPLL2_D2, "syspll2_d2", "main_h364m", 1, 2),
	FACTOR(CLK_TOP_SYSPLL2_D4, "syspll2_d4", "main_h364m", 1, 4),
	FACTOR(CLK_TOP_SYSPLL2_D8, "syspll2_d8", "main_h364m", 1, 8),
	FACTOR(CLK_TOP_SYSPLL3_D2, "syspll3_d2", "main_h218p4m", 1, 2),
	FACTOR(CLK_TOP_SYSPLL3_D4, "syspll3_d4", "main_h218p4m", 1, 4),
	FACTOR(CLK_TOP_SYSPLL4_D2, "syspll4_d2", "main_h156m", 1, 2),
	FACTOR(CLK_TOP_SYSPLL4_D4, "syspll4_d4", "main_h156m", 1, 4),

	FACTOR(CLK_TOP_TVDPLL_D2, "tvdpll_d2", "tvdpll", 1, 2),
	FACTOR(CLK_TOP_TVDPLL_D4, "tvdpll_d4", "tvdpll", 1, 4),
	FACTOR(CLK_TOP_TVDPLL_D8, "tvdpll_d8", "tvdpll", 1, 8),
	FACTOR(CLK_TOP_TVDPLL_D16, "tvdpll_d16", "tvdpll", 1, 16),

	FACTOR(CLK_TOP_UNIVPLL_D2, "univpll_d2", "univ_624m", 1, 1),
	FACTOR(CLK_TOP_UNIVPLL_D2P5, "univpll_d2p5", "univ_249p6m", 2, 1),
	FACTOR(CLK_TOP_UNIVPLL_D3, "univpll_d3", "univ_416m", 1, 1),
	FACTOR(CLK_TOP_UNIVPLL_D5, "univpll_d5", "univ_249p6m", 1, 1),
	FACTOR(CLK_TOP_UNIVPLL_D7, "univpll_d7", "univ_178p3m", 1, 1),
	FACTOR(CLK_TOP_UNIVPLL_D26, "univpll_d26", "univ_48m", 1, 1),
	FACTOR(CLK_TOP_UNIVPLL1_D2, "univpll1_d2", "univ_624m", 1, 2),
	FACTOR(CLK_TOP_UNIVPLL1_D4, "univpll1_d4", "univ_624m", 1, 4),
	FACTOR(CLK_TOP_UNIVPLL2_D2, "univpll2_d2", "univ_416m", 1, 2),
	FACTOR(CLK_TOP_UNIVPLL2_D4, "univpll2_d4", "univ_416m", 1, 4),
	FACTOR(CLK_TOP_UNIVPLL2_D8, "univpll2_d8", "univ_416m", 1, 8),
	FACTOR(CLK_TOP_UNIVPLL3_D2, "univpll3_d2", "univ_249p6m", 1, 2),
	FACTOR(CLK_TOP_UNIVPLL3_D4, "univpll3_d4", "univ_249p6m", 1, 4),
	FACTOR(CLK_TOP_UNIVPLL3_D8, "univpll3_d8", "univ_249p6m", 1, 8),

	FACTOR(CLK_TOP_VENCPLL, "vencpll_ck", "vencpll", 1, 1),
};

static const char * const axi_parents[] = { "clk26m", "syspll1_d4" };
static const char * const ddrphycfg_parents[] = { "clk26m", "syspll1_d8" };
static const char * const mm_parents[] = {
	"clk26m", "syspll_d3", "univpll_d3", "vencpll_ck"
};
static const char * const pwm_parents[] = {
	"clk26m", "univpll2_d2", "univpll2_d4"
};
static const char * const vdec_parents[] = {
	"clk26m", "syspll_d3", "syspll1_d2", "univpll1_d2", "syspll1_d4"
};
static const char * const mfg_parents[] = {
	"clk26m", "mmpll_ck", "univpll_d3", "syspll_d3"
};
static const char * const uart_parents[] = { "clk26m", "univpll2_d8" };
static const char * const spi_parents[] = { "clk26m", "syspll3_d2" };
static const char * const msdc30_parents[] = {
	"clk26m", "univpll2_d2", "msdcpll_d2", "univpll1_d4",
	"syspll2_d2", "syspll_d7", "univpll_d7"
};
static const char * const audio_parents[] = {
	"clk26m", "syspll3_d4", "syspll4_d4", "syspll1_d16"
};
static const char * const aud_intbus_parents[] = {
	"clk26m", "syspll1_d4", "syspll4_d2"
};
static const char * const pmicspi_parents[] = { "clk26m", "univpll_d26" };
static const char * const scp_parents[] = {
	"clk26m", "mpll_208m_ck", "syspll1_d4"
};
static const char * const dpi0_parents[] = {
	"clk26m", "lvdspll_ck", "lvdspll_d2", "lvdspll_d4", "lvdspll_d8"
};
static const char * const dpi1_parents[] = {
	"clk26m", "tvdpll_d2", "tvdpll_d4", "tvdpll_d8", "tvdpll_d16"
};
static const char * const aud_1_parents[] = { "clk26m", "apll1_ck" };
static const char * const aud_2_parents[] = { "clk26m", "apll2_ck" };

static const struct mtk_mux top_muxes[] = {
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_AXI_SEL, "axi_sel", axi_parents,
		0x040, 0x044, 0x048, 0, 1, 7, 0x004, 0, CLK_IS_CRITICAL),
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_DDRPHYCFG_SEL, "ddrphycfg_sel", ddrphycfg_parents,
		0x040, 0x044, 0x048, 16, 1, 23, 0x004, 2, CLK_IS_CRITICAL),
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_MM_SEL, "mm_sel", mm_parents,
		0x040, 0x044, 0x048, 24, 2, 31, 0x004, 3, CLK_IS_CRITICAL),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_PWM_SEL, "pwm_sel", pwm_parents,
		0x050, 0x054, 0x058, 0, 2, 7, 0x004, 4),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_VDEC_SEL, "vdec_sel", vdec_parents,
		0x050, 0x054, 0x058, 8, 3, 15, 0x004, 5),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MFG_SEL, "mfg_sel", mfg_parents,
		0x050, 0x054, 0x058, 24, 2, 31, 0x004, 7),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_UART_SEL, "uart_sel", uart_parents,
		0x060, 0x064, 0x068, 8, 1, 15, 0x004, 9),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SPI_SEL, "spi_sel", spi_parents,
		0x060, 0x064, 0x068, 16, 1, 23, 0x004, 10),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MSDC30_0_SEL, "msdc30_0_sel", msdc30_parents,
		0x070, 0x074, 0x078, 0, 3, 7, 0x004, 12),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MSDC30_1_SEL, "msdc30_1_sel", msdc30_parents,
		0x070, 0x074, 0x078, 8, 3, 15, 0x004, 13),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_MSDC30_2_SEL, "msdc30_2_sel", msdc30_parents,
		0x070, 0x074, 0x078, 16, 3, 23, 0x004, 14),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUDIO_SEL, "audio_sel", audio_parents,
		0x080, 0x084, 0x088, 16, 2, 23, 0x004, 17),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUD_INTBUS_SEL, "aud_intbus_sel", aud_intbus_parents,
		0x080, 0x084, 0x088, 24, 2, 31, 0x004, 18),
	MUX_GATE_CLR_SET_UPD_FLAGS(CLK_TOP_PMICSPI_SEL, "pmicspi_sel", pmicspi_parents,
		0x090, 0x094, 0x098, 0, 1, 7, 0x004, 19, CLK_IS_CRITICAL),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_SCP_SEL, "scp_sel", scp_parents,
		0x090, 0x094, 0x098, 8, 2, 15, 0x004, 20),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DPI0_SEL, "dpi0_sel", dpi0_parents,
		0x0a0, 0x0a4, 0x0a8, 0, 3, 7, 0x004, 23),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUD_1_SEL, "aud_1_sel", aud_1_parents,
		0x0a0, 0x0a4, 0x0a8, 16, 1, 23, 0x004, 25),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_AUD_2_SEL, "aud_2_sel", aud_2_parents,
		0x0a0, 0x0a4, 0x0a8, 24, 1, 31, 0x004, 26),
	MUX_GATE_CLR_SET_UPD(CLK_TOP_DPI1_SEL, "dpi1_sel", dpi1_parents,
		0x0b0, 0x0b4, 0x0b8, 0, 3, 7, 0x004, 6),
};

static const struct mtk_clk_desc top_desc = {
	/*
	 * Reserve space up to CLK_TOP_NR_CLK (sparse IDs in top_divs/top_muxes):
	 * mtk_clk_simple_probe() sums all num_* fields, and only accesses
	 * mcd->clks when non-NULL.
	 */
	.num_clks = CLK_TOP_NR_CLK,
	.factor_clks = top_divs,
	.num_factor_clks = ARRAY_SIZE(top_divs),
	.mux_clks = top_muxes,
	.num_mux_clks = ARRAY_SIZE(top_muxes),
	.clk_lock = &mt8163_top_clk_lock,
};

static const struct of_device_id of_match_clk_mt8163_topckgen[] = {
	{ .compatible = "mediatek,mt8163-topckgen", .data = &top_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt8163_topckgen);

static struct platform_driver clk_mt8163_topckgen_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt8163-topckgen",
		.of_match_table = of_match_clk_mt8163_topckgen,
	},
};
builtin_platform_driver(clk_mt8163_topckgen_drv);

MODULE_DESCRIPTION("MediaTek MT8163 topckgen clocks driver");
MODULE_LICENSE("GPL");
