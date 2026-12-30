// SPDX-License-Identifier: GPL-2.0-only
/*
 * GalaxyCore GC5025 5MP RAW10 MIPI CSI-2 image sensor driver.
 *
 * Register tables extracted from F(x)tec Pro1 (QX1000) vendor
 * libmmcamera_gc5025.so (24 MHz EXTCLK, 2-lane CSI-2, 0x37 7-bit I2C).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define GC5025_REG_PAGE			0xfe
#define GC5025_REG_CHIP_ID_H		0xf0
#define GC5025_REG_CHIP_ID_L		0xf1
#define GC5025_CHIP_ID			0x5025

#define GC5025_REG_STREAM		0x3f
#define GC5025_STREAM_OFF		0x01
#define GC5025_STREAM_ON		0x91

#define GC5025_EXTCLK_FREQ		24000000
#define GC5025_WIDTH			2592
#define GC5025_HEIGHT			1944
#define GC5025_HTS			4536
#define GC5025_VTS			2112
#define GC5025_PIXEL_RATE		288000000ULL
#define GC5025_LINK_FREQ		540000000ULL

struct gc5025_reg {
	u8 addr;
	u8 val;
};

static const char * const gc5025_supply_names[] = {
	"vio",
	"vana",
	"vdig",
};

static const s64 gc5025_link_freq_menu[] = {
	GC5025_LINK_FREQ,
};

static const struct gc5025_reg gc5025_init_regs[] = {
	{ 0xfe, 0x00 }, { 0xfe, 0x00 }, { 0xfe, 0x00 }, { 0xf7, 0x01 },
	{ 0xf8, 0x11 }, { 0xf9, 0x00 }, { 0xfa, 0xa0 }, { 0xfc, 0x2a },
	{ 0xfe, 0x03 }, { 0x01, 0x07 }, { 0xfc, 0x2e }, { 0xfe, 0x00 },
	{ 0x88, 0x03 }, { 0x03, 0x07 }, { 0x04, 0x08 }, { 0x05, 0x02 },
	{ 0x06, 0x37 }, { 0x08, 0x90 }, { 0x0a, 0x1c }, { 0x0c, 0x04 },
	{ 0x0d, 0x07 }, { 0x0e, 0x9c }, { 0x0f, 0x0a }, { 0x10, 0x30 },
	{ 0x17, 0xc0 }, { 0x18, 0x02 }, { 0x19, 0x17 }, { 0x1a, 0x1a },
	{ 0x1e, 0x90 }, { 0x1f, 0xb0 }, { 0x20, 0x2b }, { 0x21, 0x2b },
	{ 0x26, 0x2b }, { 0x25, 0xc1 }, { 0x27, 0x64 }, { 0x28, 0x00 },
	{ 0x29, 0x3f }, { 0x2b, 0x80 }, { 0x30, 0x11 }, { 0x31, 0x20 },
	{ 0x32, 0xa0 }, { 0x33, 0x00 }, { 0x34, 0x55 }, { 0x3a, 0x00 },
	{ 0x3b, 0x00 }, { 0x81, 0x60 }, { 0xcb, 0x02 }, { 0xcd, 0x2d },
	{ 0xcf, 0x50 }, { 0xd0, 0xb3 }, { 0xd1, 0x18 }, { 0xd9, 0xaa },
	{ 0xdc, 0x03 }, { 0xdd, 0xaa }, { 0xe0, 0x00 }, { 0xe1, 0x0a },
	{ 0xe3, 0x2a }, { 0xe4, 0xa0 }, { 0xe5, 0x06 }, { 0xe6, 0x10 },
	{ 0xe7, 0xc2 }, { 0xfe, 0x10 }, { 0xfe, 0x00 }, { 0xfe, 0x10 },
	{ 0xfe, 0x00 }, { 0x1c, 0x2c }, { 0x2f, 0x4d }, { 0x38, 0x04 },
	{ 0x39, 0x02 }, { 0x3c, 0x08 }, { 0x3d, 0x0f }, { 0xd3, 0xc4 },
	{ 0x43, 0x08 }, { 0x1d, 0x00 }, { 0x80, 0x10 }, { 0x89, 0x03 },
	{ 0xfe, 0x01 }, { 0x88, 0xf7 }, { 0x8a, 0x03 }, { 0x8e, 0xc7 },
	{ 0xfe, 0x00 }, { 0x40, 0x22 }, { 0x41, 0x28 }, { 0x42, 0x04 },
	{ 0x4e, 0x0f }, { 0x4f, 0xf0 }, { 0x67, 0x0c }, { 0xae, 0x40 },
	{ 0xaf, 0x04 }, { 0x60, 0x00 }, { 0x61, 0x80 }, { 0xb0, 0x58 },
	{ 0xb1, 0x01 }, { 0xb2, 0x00 }, { 0xb6, 0x00 }, { 0x86, 0x50 },
	{ 0x00, 0x0d }, { 0x91, 0x00 }, { 0x92, 0x02 }, { 0x94, 0x03 },
	{ 0xfe, 0x03 }, { 0x02, 0x03 }, { 0x03, 0x8e }, { 0x06, 0x80 },
	{ 0x15, 0x00 }, { 0x16, 0x09 }, { 0x18, 0x0a }, { 0x21, 0x10 },
	{ 0x22, 0x05 }, { 0x23, 0x20 }, { 0x24, 0x02 }, { 0x25, 0x20 },
	{ 0x26, 0x08 }, { 0x29, 0x06 }, { 0x2a, 0x0a }, { 0x2b, 0x08 },
	{ 0xfe, 0x00 },
};

struct gc5025 {
	struct i2c_client *client;
	struct v4l2_subdev sd;
	struct media_pad pad;

	struct clk *xvclk;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *standby_gpio;
	struct regulator_bulk_data supplies[ARRAY_SIZE(gc5025_supply_names)];

	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;

	bool streaming;
};

static inline struct gc5025 *to_gc5025(struct v4l2_subdev *sd)
{
	return container_of(sd, struct gc5025, sd);
}

static int gc5025_write_reg(struct gc5025 *gc5025, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	int ret;

	ret = i2c_master_send(gc5025->client, buf, sizeof(buf));
	if (ret != sizeof(buf))
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int gc5025_read_reg(struct gc5025 *gc5025, u8 reg, u8 *val)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = gc5025->client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = gc5025->client->addr,
			.flags = I2C_M_RD,
			.len = 1,
			.buf = val,
		},
	};
	int ret;

	ret = i2c_transfer(gc5025->client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int gc5025_write_regs(struct gc5025 *gc5025,
			     const struct gc5025_reg *regs, u32 num_regs)
{
	u32 i;
	int ret;

	for (i = 0; i < num_regs; i++) {
		ret = gc5025_write_reg(gc5025, regs[i].addr, regs[i].val);
		if (ret)
			return ret;
	}

	return 0;
}

static int gc5025_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct gc5025 *gc5025 = to_gc5025(sd);
	int ret;

	gpiod_set_value_cansleep(gc5025->reset_gpio, 1);
	gpiod_set_value_cansleep(gc5025->standby_gpio, 0);

	ret = regulator_bulk_enable(ARRAY_SIZE(gc5025->supplies),
				    gc5025->supplies);
	if (ret) {
		dev_err(dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	gpiod_set_value_cansleep(gc5025->standby_gpio, 1);
	usleep_range(5000, 10000);

	ret = clk_prepare_enable(gc5025->xvclk);
	if (ret) {
		dev_err(dev, "failed to enable xvclk: %d\n", ret);
		goto err_reg;
	}

	usleep_range(5000, 10000);
	gpiod_set_value_cansleep(gc5025->reset_gpio, 0);
	usleep_range(10000, 15000);

	return 0;

err_reg:
	gpiod_set_value_cansleep(gc5025->standby_gpio, 0);
	regulator_bulk_disable(ARRAY_SIZE(gc5025->supplies), gc5025->supplies);
	return ret;
}

static int gc5025_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct gc5025 *gc5025 = to_gc5025(sd);

	gpiod_set_value_cansleep(gc5025->reset_gpio, 1);
	gpiod_set_value_cansleep(gc5025->standby_gpio, 0);
	clk_disable_unprepare(gc5025->xvclk);
	regulator_bulk_disable(ARRAY_SIZE(gc5025->supplies), gc5025->supplies);

	return 0;
}

static int gc5025_identify(struct gc5025 *gc5025)
{
	u8 hi = 0, lo = 0;
	u16 id;
	int ret;

	ret = gc5025_write_reg(gc5025, GC5025_REG_PAGE, 0x00);
	if (ret)
		return ret;

	ret = gc5025_read_reg(gc5025, GC5025_REG_CHIP_ID_H, &hi);
	if (ret)
		return ret;

	ret = gc5025_read_reg(gc5025, GC5025_REG_CHIP_ID_L, &lo);
	if (ret)
		return ret;

	id = ((u16)hi << 8) | lo;
	if (id != GC5025_CHIP_ID) {
		dev_err(&gc5025->client->dev, "unexpected chip id: 0x%04x\n", id);
		return -ENODEV;
	}

	dev_info(&gc5025->client->dev,
		 "detected GalaxyCore GC5025 (chip id 0x%04x)\n", id);
	return 0;
}

static int gc5025_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	return 0;
}

static int gc5025_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index > 0 || fse->code != MEDIA_BUS_FMT_SRGGB10_1X10)
		return -EINVAL;

	fse->min_width = GC5025_WIDTH;
	fse->max_width = GC5025_WIDTH;
	fse->min_height = GC5025_HEIGHT;
	fse->max_height = GC5025_HEIGHT;
	return 0;
}

static void gc5025_fill_fmt(struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = GC5025_WIDTH;
	fmt->height = GC5025_HEIGHT;
	fmt->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int gc5025_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *sd_state,
			  struct v4l2_subdev_format *fmt)
{
	struct v4l2_mbus_framefmt *mbus_fmt;

	mbus_fmt = v4l2_subdev_state_get_format(sd_state, fmt->pad);
	gc5025_fill_fmt(mbus_fmt);
	fmt->format = *mbus_fmt;

	return 0;
}

static int gc5025_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *sd_state)
{
	struct v4l2_mbus_framefmt *fmt;

	fmt = v4l2_subdev_state_get_format(sd_state, 0);
	gc5025_fill_fmt(fmt);

	return 0;
}

static int gc5025_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct gc5025 *gc5025 = to_gc5025(sd);
	struct i2c_client *client = gc5025->client;
	int ret;

	ret = pm_runtime_resume_and_get(&client->dev);
	if (ret < 0)
		return ret;

	ret = gc5025_write_regs(gc5025, gc5025_init_regs,
				ARRAY_SIZE(gc5025_init_regs));
	if (ret) {
		dev_err(&client->dev, "failed to write init regs: %d\n", ret);
		goto err_pm;
	}

	ret = __v4l2_ctrl_handler_setup(&gc5025->ctrls);
	if (ret)
		goto err_pm;

	ret = gc5025_write_reg(gc5025, GC5025_REG_PAGE, 0x00);
	if (ret)
		goto err_pm;
	ret = gc5025_write_reg(gc5025, GC5025_REG_STREAM, GC5025_STREAM_ON);
	if (ret)
		goto err_pm;
	ret = gc5025_write_reg(gc5025, GC5025_REG_PAGE, 0x00);
	if (ret)
		goto err_pm;

	gc5025->streaming = true;
	return 0;

err_pm:
	pm_runtime_put(&client->dev);
	return ret;
}

static int gc5025_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct gc5025 *gc5025 = to_gc5025(sd);
	struct i2c_client *client = gc5025->client;

	gc5025_write_reg(gc5025, GC5025_REG_PAGE, 0x00);
	gc5025_write_reg(gc5025, GC5025_REG_STREAM, GC5025_STREAM_OFF);
	gc5025_write_reg(gc5025, GC5025_REG_PAGE, 0x00);

	gc5025->streaming = false;
	pm_runtime_put(&client->dev);

	return 0;
}

static const struct v4l2_subdev_pad_ops gc5025_pad_ops = {
	.enum_mbus_code = gc5025_enum_mbus_code,
	.enum_frame_size = gc5025_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = gc5025_set_fmt,
	.enable_streams = gc5025_enable_streams,
	.disable_streams = gc5025_disable_streams,
};

static const struct v4l2_subdev_video_ops gc5025_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_ops gc5025_subdev_ops = {
	.video = &gc5025_video_ops,
	.pad = &gc5025_pad_ops,
};

static const struct v4l2_subdev_internal_ops gc5025_internal_ops = {
	.init_state = gc5025_init_state,
};

static int gc5025_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gc5025 *gc5025;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct fwnode_handle *ep;
	unsigned int i;
	int ret;

	gc5025 = devm_kzalloc(dev, sizeof(*gc5025), GFP_KERNEL);
	if (!gc5025)
		return -ENOMEM;

	gc5025->client = client;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!ep)
		return dev_err_probe(dev, -EINVAL, "no endpoint found\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return dev_err_probe(dev, ret, "failed to parse endpoint\n");

	v4l2_fwnode_endpoint_free(&bus_cfg);

	gc5025->xvclk = devm_clk_get(dev, NULL);
	if (IS_ERR(gc5025->xvclk))
		return dev_err_probe(dev, PTR_ERR(gc5025->xvclk),
				     "failed to get xvclk\n");

	ret = clk_set_rate(gc5025->xvclk, GC5025_EXTCLK_FREQ);
	if (ret)
		dev_warn(dev, "failed to set xvclk rate: %d\n", ret);

	gc5025->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(gc5025->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(gc5025->reset_gpio),
				     "failed to get reset gpio\n");

	gc5025->standby_gpio = devm_gpiod_get_optional(dev, "standby",
						       GPIOD_OUT_HIGH);
	if (IS_ERR(gc5025->standby_gpio))
		return dev_err_probe(dev, PTR_ERR(gc5025->standby_gpio),
				     "failed to get standby gpio\n");

	for (i = 0; i < ARRAY_SIZE(gc5025_supply_names); i++)
		gc5025->supplies[i].supply = gc5025_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(gc5025->supplies),
				      gc5025->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	v4l2_i2c_subdev_init(&gc5025->sd, client, &gc5025_subdev_ops);
	gc5025->sd.internal_ops = &gc5025_internal_ops;
	gc5025->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;

	v4l2_ctrl_handler_init(&gc5025->ctrls, 2);
	gc5025->link_freq = v4l2_ctrl_new_int_menu(&gc5025->ctrls, NULL,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(gc5025_link_freq_menu) - 1,
						   0, gc5025_link_freq_menu);
	if (gc5025->link_freq)
		gc5025->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	gc5025->pixel_rate = v4l2_ctrl_new_std(&gc5025->ctrls, NULL,
					       V4L2_CID_PIXEL_RATE,
					       GC5025_PIXEL_RATE,
					       GC5025_PIXEL_RATE, 1,
					       GC5025_PIXEL_RATE);
	if (gc5025->ctrls.error) {
		ret = gc5025->ctrls.error;
		goto err_ctrls;
	}
	gc5025->sd.ctrl_handler = &gc5025->ctrls;

	gc5025->pad.flags = MEDIA_PAD_FL_SOURCE;
	gc5025->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	ret = media_entity_pads_init(&gc5025->sd.entity, 1, &gc5025->pad);
	if (ret)
		goto err_ctrls;

	ret = v4l2_subdev_init_finalize(&gc5025->sd);
	if (ret)
		goto err_entity;

	ret = gc5025_power_on(dev);
	if (ret)
		goto err_subdev_cleanup;

	ret = gc5025_identify(gc5025);
	if (ret) {
		gc5025_power_off(dev);
		goto err_subdev_cleanup;
	}

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	ret = v4l2_async_register_subdev_sensor(&gc5025->sd);
	if (ret)
		goto err_pm;

	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	gc5025_power_off(dev);
err_subdev_cleanup:
	v4l2_subdev_cleanup(&gc5025->sd);
err_entity:
	media_entity_cleanup(&gc5025->sd.entity);
err_ctrls:
	v4l2_ctrl_handler_free(&gc5025->ctrls);
	return ret;
}

static void gc5025_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct gc5025 *gc5025 = to_gc5025(sd);

	v4l2_async_unregister_subdev(&gc5025->sd);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		gc5025_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	v4l2_subdev_cleanup(&gc5025->sd);
	media_entity_cleanup(&gc5025->sd.entity);
	v4l2_ctrl_handler_free(&gc5025->ctrls);
}

static const struct dev_pm_ops gc5025_pm_ops = {
	SET_RUNTIME_PM_OPS(gc5025_power_off, gc5025_power_on, NULL)
};

static const struct of_device_id gc5025_of_match[] = {
	{ .compatible = "galaxycore,gc5025" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, gc5025_of_match);

static struct i2c_driver gc5025_i2c_driver = {
	.driver = {
		.name = "gc5025",
		.of_match_table = gc5025_of_match,
		.pm = &gc5025_pm_ops,
	},
	.probe = gc5025_probe,
	.remove = gc5025_remove,
};
module_i2c_driver(gc5025_i2c_driver);

MODULE_DESCRIPTION("GalaxyCore GC5025 5MP RAW10 camera sensor driver");
MODULE_LICENSE("GPL");
