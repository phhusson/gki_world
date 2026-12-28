// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT8163 APMIXEDSYS PLL clock driver (Linux 6.18).
 */

#include <dt-bindings/clock/mt8163-clk.h>
#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>

#include "clk-mtk.h"
#include "clk-pll.h"

#define MT8163_PLL_FMAX		(2500UL * MHZ)
#define CON0_MT8163_RST_BAR	BIT(24)

#define PLL_B(_id, _name, _reg, _pwr_reg, _en_mask, _flags, _pcwbits,	\
	      _pd_reg, _pd_shift, _tuner_reg, _pcw_reg,			\
	      _pcw_shift, _div_table) {					\
		.id = _id,						\
		.name = _name,						\
		.reg = _reg,						\
		.pwr_reg = _pwr_reg,					\
		.en_mask = _en_mask,					\
		.flags = _flags,					\
		.rst_bar_mask = CON0_MT8163_RST_BAR,			\
		.fmax = MT8163_PLL_FMAX,				\
		.pcwbits = _pcwbits,					\
		.pd_reg = _pd_reg,					\
		.pd_shift = _pd_shift,					\
		.tuner_reg = _tuner_reg,				\
		.pcw_reg = _pcw_reg,					\
		.pcw_shift = _pcw_shift,				\
		.div_table = _div_table,				\
	}

#define PLL(_id, _name, _reg, _pwr_reg, _en_mask, _flags, _pcwbits,	\
	    _pd_reg, _pd_shift, _tuner_reg, _pcw_reg, _pcw_shift)	\
	PLL_B(_id, _name, _reg, _pwr_reg, _en_mask, _flags, _pcwbits,	\
	      _pd_reg, _pd_shift, _tuner_reg, _pcw_reg, _pcw_shift,	\
	      NULL)

static const struct mtk_pll_div_table mmpll_div_table[] = {
	{ .div = 0, .freq = MT8163_PLL_FMAX },
	{ .div = 1, .freq = 1000000000 },
	{ .div = 2, .freq = 625000000 },
	{ .div = 3, .freq = 253500000 },
	{ .div = 4, .freq = 126750000 },
	{ /* sentinel */ }
};

static const struct mtk_pll_data plls[] = {
	{
		.id = CLK_APMIXED_ARMPLL,
		.name = "armpll",
		.reg = 0x210,
		.pwr_reg = 0x21c,
		.en_mask = 0x1,
		.flags = PLL_AO,
		.pcwbits = 21,
		.pd_reg = 0x214,
		.pd_shift = 24,
		.tuner_reg = 0x0,
		.pcw_reg = 0x214,
		.pcw_shift = 0,
		.fmin = 500 * MHZ,
		.fmax = 1500 * MHZ,
	},
	PLL(CLK_APMIXED_MAINPLL, "mainpll", 0x220, 0x22c, 0x1, HAVE_RST_BAR,
	    21, 0x220, 4, 0x0, 0x224, 0),
	PLL(CLK_APMIXED_UNIVPLL, "univpll", 0x230, 0x23c, 0x1, HAVE_RST_BAR,
	    21, 0x230, 4, 0x0, 0x234, 0),
	PLL_B(CLK_APMIXED_MMPLL, "mmpll", 0x240, 0x24c, 0x1, 0,
	      21, 0x244, 24, 0x0, 0x244, 0, mmpll_div_table),
	PLL(CLK_APMIXED_MSDCPLL, "msdcpll", 0x250, 0x25c, 0x1, 0,
	    21, 0x250, 4, 0x0, 0x254, 0),
	PLL(CLK_APMIXED_VENCPLL, "vencpll", 0x260, 0x26c, 0x1, 0,
	    21, 0x260, 4, 0x0, 0x264, 0),
	PLL(CLK_APMIXED_TVDPLL, "tvdpll", 0x270, 0x27c, 0x1, 0,
	    21, 0x270, 4, 0x0, 0x274, 0),
	PLL(CLK_APMIXED_MPLL, "mpll", 0x280, 0x28c, 0x1, 0,
	    21, 0x280, 4, 0x0, 0x284, 0),
	PLL(CLK_APMIXED_AUD1PLL, "aud1pll", 0x2a0, 0x2ac, 0x1, 0,
	    31, 0x2a0, 4, 0x300, 0x2a4, 0),
	PLL(CLK_APMIXED_AUD2PLL, "aud2pll", 0x2b0, 0x2bc, 0x1, 0,
	    31, 0x2b0, 4, 0x304, 0x2b4, 0),
	PLL(CLK_APMIXED_LVDSPLL, "lvdspll", 0x2c0, 0x2cc, 0x1, 0,
	    21, 0x2c0, 4, 0x0, 0x2c4, 0),
};

static int clk_mt8163_apmixed_probe(struct platform_device *pdev)
{
	struct clk_hw_onecell_data *clk_data;
	struct device *dev = &pdev->dev;
	int ret;

	if (!devm_platform_ioremap_resource(pdev, 0))
		return -ENOMEM;

	clk_data = mtk_devm_alloc_clk_data(dev, CLK_APMIXED_NR_CLK);
	if (!clk_data)
		return -ENOMEM;

	ret = mtk_clk_register_plls(dev, plls, ARRAY_SIZE(plls), clk_data);
	if (ret)
		return ret;

	ret = of_clk_add_hw_provider(dev->of_node, of_clk_hw_onecell_get,
				     clk_data);
	if (ret)
		mtk_clk_unregister_plls(plls, ARRAY_SIZE(plls), clk_data);

	return ret;
}

static const struct of_device_id of_match_clk_mt8163_apmixed[] = {
	{ .compatible = "mediatek,mt8163-apmixedsys" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt8163_apmixed);

static struct platform_driver clk_mt8163_apmixed_drv = {
	.probe = clk_mt8163_apmixed_probe,
	.driver = {
		.name = "clk-mt8163-apmixed",
		.of_match_table = of_match_clk_mt8163_apmixed,
	},
};
builtin_platform_driver(clk_mt8163_apmixed_drv);

MODULE_DESCRIPTION("MediaTek MT8163 apmixedsys PLL clock driver");
MODULE_LICENSE("GPL");
