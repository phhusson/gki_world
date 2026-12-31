// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal MIPI-DSI video-mode panel driver for Asus ZenPad 10 (P028 / Z301M).
 *
 * Timings match the live LK/bootloader DSI0 configuration (800x1280, RGB888,
 * 4 lanes, SYNC_EVENT video mode, ~482 Mbps/lane / ~73.944 MHz pixel clock).
 */

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

struct p028_panel {
	struct drm_panel base;
	struct mipi_dsi_device *dsi;
	bool asleep;
};

static const struct drm_display_mode p028_default_mode = {
	.clock		= 73944,
	.hdisplay	= 800,
	.hsync_start	= 800 + 104,
	.hsync_end	= 800 + 104 + 8,
	.htotal		= 800 + 104 + 8 + 36,
	.vdisplay	= 1280,
	.vsync_start	= 1280 + 8,
	.vsync_end	= 1280 + 8 + 4,
	.vtotal		= 1280 + 8 + 4 + 8,
	.width_mm	= 136,
	.height_mm	= 217,
};

static int p028_panel_prepare(struct drm_panel *panel)
{
	struct p028_panel *ctx = container_of(panel, struct p028_panel, base);
	int ret;

	if (!ctx->asleep)
		return 0;

	ret = mipi_dsi_dcs_exit_sleep_mode(ctx->dsi);
	if (ret)
		dev_warn(&ctx->dsi->dev, "exit_sleep_mode failed: %d\n", ret);
	msleep(120);

	ret = mipi_dsi_dcs_set_display_on(ctx->dsi);
	if (ret)
		dev_warn(&ctx->dsi->dev, "set_display_on failed: %d\n", ret);
	msleep(20);

	ctx->asleep = false;
	return 0;
}

static int p028_panel_unprepare(struct drm_panel *panel)
{
	struct p028_panel *ctx = container_of(panel, struct p028_panel, base);
	int ret;

	ret = mipi_dsi_dcs_set_display_off(ctx->dsi);
	if (ret)
		dev_warn(&ctx->dsi->dev, "set_display_off failed: %d\n", ret);
	msleep(20);

	ret = mipi_dsi_dcs_enter_sleep_mode(ctx->dsi);
	if (ret)
		dev_warn(&ctx->dsi->dev, "enter_sleep_mode failed: %d\n", ret);
	msleep(50);

	ctx->asleep = true;
	return 0;
}

static int p028_panel_get_modes(struct drm_panel *panel,
				struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &p028_default_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, mode);

	connector->display_info.width_mm = p028_default_mode.width_mm;
	connector->display_info.height_mm = p028_default_mode.height_mm;
	return 1;
}

static const struct drm_panel_funcs p028_panel_funcs = {
	.prepare	= p028_panel_prepare,
	.unprepare	= p028_panel_unprepare,
	.get_modes	= p028_panel_get_modes,
};

static int p028_panel_probe(struct mipi_dsi_device *dsi)
{
	struct p028_panel *ctx;
	int ret;

	ctx = devm_kzalloc(&dsi->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	ret = devm_regulator_get_enable(&dsi->dev, "vddio");
	if (ret)
		return dev_err_probe(&dsi->dev, ret, "failed to enable vddio\n");

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_LPM;

	drm_panel_init(&ctx->base, &dsi->dev, &p028_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);
	ret = drm_panel_of_backlight(&ctx->base);
	if (ret)
		return ret;
	drm_panel_add(&ctx->base);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->base);
		return ret;
	}

	return 0;
}

static void p028_panel_remove(struct mipi_dsi_device *dsi)
{
	struct p028_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->base);
}

static const struct of_device_id p028_panel_of_match[] = {
	{ .compatible = "asus,p028-panel" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, p028_panel_of_match);

static struct mipi_dsi_driver p028_panel_driver = {
	.probe = p028_panel_probe,
	.remove = p028_panel_remove,
	.driver = {
		.name = "panel-asus-p028",
		.of_match_table = p028_panel_of_match,
	},
};
module_mipi_dsi_driver(p028_panel_driver);

MODULE_DESCRIPTION("Asus ZenPad 10 (P028) MIPI-DSI panel driver");
MODULE_LICENSE("GPL");
