// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT8163 MultiMedia (MMSYS) clock gates driver (Linux 6.18).
 */

#include <dt-bindings/clock/mt8163-clk.h>
#include <linux/clk-provider.h>
#include <linux/mfd/syscon.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>

#include "clk-gate.h"
#include "clk-mtk.h"

struct clk_mt8163_mm {
	struct clk_hw_onecell_data *clk_data;
	struct regmap *regmap;
};

static const struct mtk_gate_regs mm0_cg_regs = {
	.set_ofs = 0x104,
	.clr_ofs = 0x108,
	.sta_ofs = 0x100,
};

static const struct mtk_gate_regs mm1_cg_regs = {
	.set_ofs = 0x114,
	.clr_ofs = 0x118,
	.sta_ofs = 0x110,
};

#define GATE_MM0(_id, _name, _parent, _shift) \
	GATE_MTK(_id, _name, _parent, &mm0_cg_regs, _shift, &mtk_clk_gate_ops_setclr)

#define GATE_MM0_FLAGS(_id, _name, _parent, _shift, _flags) \
	GATE_MTK_FLAGS(_id, _name, _parent, &mm0_cg_regs, _shift, &mtk_clk_gate_ops_setclr, _flags)

#define GATE_MM1(_id, _name, _parent, _shift) \
	GATE_MTK(_id, _name, _parent, &mm1_cg_regs, _shift, &mtk_clk_gate_ops_setclr)

static const struct mtk_gate mm_clks[] = {
	/* MM0 */
	GATE_MM0_FLAGS(CLK_MM_SMI_COMMON, "mm_smi_common", "mm_sel", 0, CLK_IGNORE_UNUSED),
	GATE_MM0_FLAGS(CLK_MM_SMI_LARB0, "mm_smi_larb0", "mm_sel", 1, CLK_IGNORE_UNUSED),
	GATE_MM0(CLK_MM_CAM_MDP, "mm_cam_mdp", "mm_sel", 2),
	GATE_MM0(CLK_MM_MDP_RDMA, "mm_mdp_rdma", "mm_sel", 3),
	GATE_MM0(CLK_MM_MDP_RSZ0, "mm_mdp_rsz0", "mm_sel", 4),
	GATE_MM0(CLK_MM_MDP_RSZ1, "mm_mdp_rsz1", "mm_sel", 5),
	GATE_MM0(CLK_MM_MDP_TDSHP, "mm_mdp_tdshp", "mm_sel", 6),
	GATE_MM0(CLK_MM_MDP_WDMA, "mm_mdp_wdma", "mm_sel", 7),
	GATE_MM0(CLK_MM_MDP_WROT, "mm_mdp_wrot", "mm_sel", 8),
	GATE_MM0(CLK_MM_FAKE_ENG, "mm_fake_eng", "mm_sel", 9),
	GATE_MM0(CLK_MM_DISP_OVL0, "mm_disp_ovl0", "mm_sel", 10),
	GATE_MM0(CLK_MM_DISP_OVL1, "mm_disp_ovl1", "mm_sel", 11),
	GATE_MM0(CLK_MM_DISP_RDMA0, "mm_disp_rdma0", "mm_sel", 12),
	GATE_MM0(CLK_MM_DISP_RDMA1, "mm_disp_rdma1", "mm_sel", 13),
	GATE_MM0(CLK_MM_DISP_WDMA0, "mm_disp_wdma0", "mm_sel", 14),
	GATE_MM0(CLK_MM_DISP_COLOR, "mm_disp_color", "mm_sel", 15),
	GATE_MM0(CLK_MM_DISP_CCORR, "mm_disp_ccorr", "mm_sel", 16),
	GATE_MM0(CLK_MM_DISP_AAL, "mm_disp_aal", "mm_sel", 17),
	GATE_MM0(CLK_MM_DISP_GAMMA, "mm_disp_gamma", "mm_sel", 18),
	GATE_MM0(CLK_MM_DISP_DITHER, "mm_disp_dither", "mm_sel", 19),
	GATE_MM0(CLK_MM_DISP_UFOE, "mm_disp_ufoe", "mm_sel", 20),
	GATE_MM0(CLK_MM_DISP_WDMA1, "mm_disp_wdma1", "mm_sel", 23),
	/* MM1 */
	GATE_MM1(CLK_MM_DISP_PWM_MM, "mm_disp_pwm0mm", "mm_sel", 0),
	GATE_MM1(CLK_MM_DISP_PWM_26M, "mm_disp_pwm026m", "pwm_sel", 1),
	GATE_MM1(CLK_MM_DSI_ENGINE, "mm_dsi0_engine", "mm_sel", 2),
	GATE_MM1(CLK_MM_DSI_DIGITAL, "mm_dsi0_digital", "mm_sel", 3),
	GATE_MM1(CLK_MM_DPI0_PIXEL, "mm_dpi_pixel", "mm_sel", 4),
	GATE_MM1(CLK_MM_DPI0_ENGINE, "mm_dpi_engine", "mm_sel", 5),
	GATE_MM1(CLK_MM_LVDS_PIXEL, "mm_lvds_pixel", "mm_sel", 6),
	GATE_MM1(CLK_MM_LVDS_CTS, "mm_lvds_cts", "mm_sel", 7),
	GATE_MM1(CLK_MM_DPI1_PIXEL, "mm_dpi1_pixel", "mm_sel", 8),
	GATE_MM1(CLK_MM_DPI1_ENGINE, "mm_dpi1_engine", "mm_sel", 9),
};

static int clk_mt8163_mm_runtime_resume(struct device *dev)
{
	struct clk_mt8163_mm *priv = dev_get_drvdata(dev);

	/*
	 * MMSYS_CG_CON0 resets all clock gates to 1 (gated) when the MM
	 * MTCMOS domain powers back on.  Ungate SMI_COMMON and SMI_LARB0 so
	 * display/ISP DMA can reach EMI immediately.
	 */
	if (priv && !IS_ERR_OR_NULL(priv->regmap))
		regmap_write(priv->regmap, mm0_cg_regs.clr_ofs,
			     BIT(0) | BIT(1));
	return 0;
}

static const struct dev_pm_ops clk_mt8163_mm_pm_ops = {
	RUNTIME_PM_OPS(NULL, clk_mt8163_mm_runtime_resume, NULL)
};

static int clk_mt8163_mm_probe(struct platform_device *pdev)
{
	struct clk_mt8163_mm *priv;
	struct clk_hw_onecell_data *clk_data;
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->parent ? dev->parent->of_node : dev->of_node;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	clk_data = mtk_devm_alloc_clk_data(dev, CLK_MM_NR_CLK);
	if (!clk_data)
		return -ENOMEM;

	priv->clk_data = clk_data;
	priv->regmap = syscon_node_to_regmap(node);
	platform_set_drvdata(pdev, priv);

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = mtk_clk_register_gates(dev, node, mm_clks, ARRAY_SIZE(mm_clks),
				     clk_data);
	if (ret)
		return ret;

	ret = of_clk_add_hw_provider(node, of_clk_hw_onecell_get, clk_data);
	if (ret) {
		mtk_clk_unregister_gates(mm_clks, ARRAY_SIZE(mm_clks), clk_data);
		return ret;
	}

	return 0;
}

static void clk_mt8163_mm_remove(struct platform_device *pdev)
{
	struct clk_mt8163_mm *priv = platform_get_drvdata(pdev);
	struct device_node *node = pdev->dev.parent ?
				   pdev->dev.parent->of_node : pdev->dev.of_node;

	of_clk_del_provider(node);
	mtk_clk_unregister_gates(mm_clks, ARRAY_SIZE(mm_clks), priv->clk_data);
}

static const struct platform_device_id clk_mt8163_mm_id_table[] = {
	{ .name = "clk-mt8163-mm" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(platform, clk_mt8163_mm_id_table);

static struct platform_driver clk_mt8163_mm_drv = {
	.probe = clk_mt8163_mm_probe,
	.remove = clk_mt8163_mm_remove,
	.driver = {
		.name = "clk-mt8163-mm",
		.pm = pm_ptr(&clk_mt8163_mm_pm_ops),
	},
	.id_table = clk_mt8163_mm_id_table,
};
builtin_platform_driver(clk_mt8163_mm_drv);

MODULE_DESCRIPTION("MediaTek MT8163 MultiMedia clocks driver");
MODULE_LICENSE("GPL");
