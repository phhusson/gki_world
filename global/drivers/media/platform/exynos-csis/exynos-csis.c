// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos9820 CSIS (MIPI CSI-2 receiver) - bring-up skeleton.
 *
 * This first step powers the CSIS through PD_ISPPRE, reads the hardware
 * version, and registers a V4L2 subdev with a sink and a source pad.  The
 * D-PHY programming and the VCDMA/DMAOUT capture path come next; streaming
 * is a no-op for now.
 */

#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>
#include <media/v4l2-subdev.h>

#define CSIS_REG_VERSION	0x0000
#define CSIS_REG_INT_SRC0	0x0014
#define CSIS_REG_INT_SRC1	0x001c

#define CSIS_DEFAULT_MBUS	MEDIA_BUS_FMT_SGRBG10_1X10
#define CSIS_DEFAULT_WIDTH	3648
#define CSIS_DEFAULT_HEIGHT	2736

struct exynos_csis {
	struct device *dev;
	void __iomem *csi;
	void __iomem *phy;
	struct clk *bus_clk;
	struct clk *cis_clk;
	struct v4l2_subdev sd;
	struct media_pad pads[2];
	struct mutex lock;
	u32 version;
	u32 frames;
};

static irqreturn_t exynos_csis_irq(int irq, void *data)
{
	struct exynos_csis *csis = data;
	u32 src0, src1;

	src0 = readl(csis->csi + CSIS_REG_INT_SRC0);
	src1 = readl(csis->csi + CSIS_REG_INT_SRC1);
	if (src0)
		writel(src0, csis->csi + CSIS_REG_INT_SRC0);
	if (src1)
		writel(src1, csis->csi + CSIS_REG_INT_SRC1);

	csis->frames++;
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

	/*
	 * No D-PHY/DMAOUT programming yet.  ISPPRE and the CSIS clocks stay
	 * on from probe, so streaming is a no-op until the capture path is
	 * implemented.
	 */
	dev_dbg(csis->dev, "CSIS stream %d (not implemented yet)\n", enable);
	return 0;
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

static const struct v4l2_subdev_ops exynos_csis_subdev_ops = {
	.video = &exynos_csis_video_ops,
	.pad = &exynos_csis_pad_ops,
};

static const struct v4l2_subdev_internal_ops exynos_csis_internal_ops = {
	.init_state = exynos_csis_init_state,
};

static const struct media_entity_operations exynos_csis_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int exynos_csis_runtime_resume(struct device *dev)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);
	int ret;

	ret = clk_prepare_enable(csis->bus_clk);
	if (ret)
		return ret;

	if (csis->cis_clk) {
		ret = clk_prepare_enable(csis->cis_clk);
		if (ret)
			clk_disable_unprepare(csis->bus_clk);
	}
	return ret;
}

static int exynos_csis_runtime_suspend(struct device *dev)
{
	struct exynos_csis *csis = dev_get_drvdata(dev);

	if (csis->cis_clk)
		clk_disable_unprepare(csis->cis_clk);
	clk_disable_unprepare(csis->bus_clk);
	return 0;
}

static const struct dev_pm_ops exynos_csis_pm_ops = {
	RUNTIME_PM_OPS(exynos_csis_runtime_suspend, exynos_csis_runtime_resume,
		       NULL)
};

static int exynos_csis_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos_csis *csis;
	int irq, ret;

	csis = devm_kzalloc(dev, sizeof(*csis), GFP_KERNEL);
	if (!csis)
		return -ENOMEM;

	csis->dev = dev;
	mutex_init(&csis->lock);

	csis->csi = devm_platform_ioremap_resource_byname(pdev, "csi");
	if (IS_ERR(csis->csi))
		return PTR_ERR(csis->csi);

	csis->phy = devm_platform_ioremap_resource_byname(pdev, "phy");
	if (IS_ERR(csis->phy))
		return PTR_ERR(csis->phy);

	csis->bus_clk = devm_clk_get_optional(dev, "bus");
	if (IS_ERR(csis->bus_clk))
		return dev_err_probe(dev, PTR_ERR(csis->bus_clk),
				     "failed to get bus clock\n");

	csis->cis_clk = devm_clk_get_optional(dev, "cis");
	if (IS_ERR(csis->cis_clk))
		return dev_err_probe(dev, PTR_ERR(csis->cis_clk),
				     "failed to get cis clock\n");

	platform_set_drvdata(pdev, csis);

	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	ret = pm_runtime_resume_and_get(dev);
	if (ret) {
		dev_err_probe(dev, ret, "failed to power the ISPPRE domain\n");
		goto err_pm;
	}

	csis->version = readl(csis->csi + CSIS_REG_VERSION);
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
	snprintf(csis->sd.name, sizeof(csis->sd.name), "exynos-csis0");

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

	/* Keep ISPPRE and the CSIS clocks on; the D-PHY/DMA path needs them. */
	return 0;

err_subdev:
	v4l2_subdev_cleanup(&csis->sd);
err_media:
	media_entity_cleanup(&csis->sd.entity);
err_power:
	pm_runtime_put_sync(dev);
err_pm:
	pm_runtime_disable(dev);
	return ret;
}

static void exynos_csis_remove(struct platform_device *pdev)
{
	struct exynos_csis *csis = platform_get_drvdata(pdev);

	v4l2_async_unregister_subdev(&csis->sd);
	v4l2_subdev_cleanup(&csis->sd);
	media_entity_cleanup(&csis->sd.entity);
	pm_runtime_put_sync(csis->dev);
	pm_runtime_disable(csis->dev);
	mutex_destroy(&csis->lock);
}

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

MODULE_DESCRIPTION("Samsung Exynos9820 CSIS bring-up");
MODULE_AUTHOR("gki_world");
MODULE_LICENSE("GPL");
