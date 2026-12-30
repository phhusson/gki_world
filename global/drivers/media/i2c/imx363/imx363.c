// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sony IMX363 12MP RAW10 MIPI CSI-2 image sensor driver.
 *
 * Register tables extracted from F(x)tec Pro1 (QX1000) vendor
 * libmmcamera_imx363.so (24 MHz EXTCLK, 4-lane CSI-2, 0x10 7-bit I2C).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>

#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define IMX363_REG_CHIP_ID		0x0016
#define IMX363_CHIP_ID			0x0363

#define IMX363_REG_MODE_SELECT		0x0100
#define IMX363_MODE_STANDBY		0x00
#define IMX363_MODE_STREAMING		0x01

#define IMX363_REG_COARSE_INT		0x0202
#define IMX363_REG_ANALOG_GAIN		0x0204
#define IMX363_REG_FRAME_LENGTH		0x0340

#define IMX363_EXTCLK_FREQ		24000000
#define IMX363_LINK_FREQ_337P5MHZ	337500000ULL
#define IMX363_LINK_FREQ_669MHZ		669000000ULL
#define IMX363_PIXEL_RATE_280MHZ	280000000ULL
#define IMX363_PIXEL_RATE_840MHZ	840000000ULL

struct imx363_reg {
	u16 addr;
	u8 val;
};

struct imx363_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts;
	u32 link_freq_idx;
	u64 pixel_rate;
	const struct imx363_reg *regs;
	u32 num_regs;
};

static const char * const imx363_supply_names[] = {
	"vio",
	"vana",
	"vdig",
};

static const s64 imx363_link_freq_menu[] = {
	IMX363_LINK_FREQ_337P5MHZ,
	IMX363_LINK_FREQ_669MHZ,
};

static const struct imx363_reg imx363_init_regs[] = {
	{ 0x0136, 0x18 },
	{ 0x0137, 0x00 },
	{ 0x31a3, 0x00 },
	{ 0x64d4, 0x01 },
	{ 0x64d5, 0xaa },
	{ 0x64d6, 0x01 },
	{ 0x64d7, 0xa9 },
	{ 0x64d8, 0x01 },
	{ 0x64d9, 0xa5 },
	{ 0x64da, 0x01 },
	{ 0x64db, 0xa1 },
	{ 0x720a, 0x24 },
	{ 0x720b, 0x89 },
	{ 0x720c, 0x85 },
	{ 0x720d, 0xa1 },
	{ 0x720e, 0x6e },
	{ 0x729c, 0x59 },
	{ 0x817c, 0xff },
	{ 0x817d, 0x80 },
	{ 0x9348, 0x96 },
	{ 0x934b, 0x8c },
	{ 0x934c, 0x82 },
	{ 0x9353, 0xaa },
	{ 0x9354, 0xaa },
	{ 0x4b68, 0xff },
	{ 0x5873, 0x0c },
	{ 0x30a1, 0x01 },
	{ 0x4b70, 0x00 },
	{ 0x4bd0, 0x00 },
	{ 0x5d0c, 0x01 },
	{ 0x5d0d, 0x02 },
	{ 0x0350, 0x00 },
};

static const struct imx363_reg imx363_mode_4032x3024[] = {
	{ 0x0112, 0x0a },
	{ 0x0113, 0x0a },
	{ 0x0114, 0x03 },
	{ 0x0220, 0x00 },
	{ 0x0221, 0x11 },
	{ 0x0340, 0x0c },
	{ 0x0341, 0x60 },
	{ 0x0342, 0x22 },
	{ 0x0343, 0x74 },
	{ 0x0381, 0x01 },
	{ 0x0383, 0x01 },
	{ 0x0385, 0x01 },
	{ 0x0387, 0x01 },
	{ 0x0900, 0x00 },
	{ 0x0901, 0x11 },
	{ 0x30f4, 0x02 },
	{ 0x30f5, 0x80 },
	{ 0x30f6, 0x00 },
	{ 0x30f7, 0xc8 },
	{ 0x31a0, 0x00 },
	{ 0x31a5, 0x00 },
	{ 0x31a6, 0x00 },
	{ 0x560f, 0xbe },
	{ 0x5856, 0x08 },
	{ 0x58d0, 0x10 },
	{ 0x734a, 0x01 },
	{ 0x734f, 0x2b },
	{ 0x7441, 0x55 },
	{ 0x7914, 0x03 },
	{ 0x7928, 0x04 },
	{ 0x7929, 0x04 },
	{ 0x793f, 0x03 },
	{ 0xbc7b, 0x18 },
	{ 0x0344, 0x00 },
	{ 0x0345, 0x00 },
	{ 0x0346, 0x00 },
	{ 0x0347, 0x00 },
	{ 0x0348, 0x0f },
	{ 0x0349, 0xbf },
	{ 0x034a, 0x0b },
	{ 0x034b, 0xcf },
	{ 0x034c, 0x0f },
	{ 0x034d, 0xc0 },
	{ 0x034e, 0x0b },
	{ 0x034f, 0xd0 },
	{ 0x0408, 0x00 },
	{ 0x0409, 0x00 },
	{ 0x040a, 0x00 },
	{ 0x040b, 0x00 },
	{ 0x040c, 0x0f },
	{ 0x040d, 0xc0 },
	{ 0x040e, 0x0b },
	{ 0x040f, 0xd0 },
	{ 0x0301, 0x03 },
	{ 0x0303, 0x02 },
	{ 0x0305, 0x04 },
	{ 0x0306, 0x00 },
	{ 0x0307, 0xd2 },
	{ 0x0309, 0x0a },
	{ 0x030b, 0x01 },
	{ 0x030d, 0x04 },
	{ 0x030e, 0x00 },
	{ 0x030f, 0xdf },
	{ 0x0310, 0x01 },
	{ 0x0202, 0x0c },
	{ 0x0203, 0x52 },
	{ 0x0224, 0x01 },
	{ 0x0225, 0xf4 },
	{ 0x0204, 0x00 },
	{ 0x0205, 0x00 },
	{ 0x0216, 0x00 },
	{ 0x0217, 0x00 },
	{ 0x020e, 0x01 },
	{ 0x020f, 0x00 },
	{ 0x0226, 0x01 },
	{ 0x0227, 0x00 },
};

static const struct imx363_reg imx363_mode_2016x1512[] = {
	{ 0x0112, 0x0a },
	{ 0x0113, 0x0a },
	{ 0x0114, 0x03 },
	{ 0x0220, 0x00 },
	{ 0x0221, 0x11 },
	{ 0x0340, 0x0b },
	{ 0x0341, 0x98 },
	{ 0x0342, 0x0c },
	{ 0x0343, 0x48 },
	{ 0x0381, 0x01 },
	{ 0x0383, 0x01 },
	{ 0x0385, 0x01 },
	{ 0x0387, 0x01 },
	{ 0x0900, 0x01 },
	{ 0x0901, 0x22 },
	{ 0x30f4, 0x02 },
	{ 0x30f5, 0x58 },
	{ 0x30f6, 0x00 },
	{ 0x30f7, 0x14 },
	{ 0x31a0, 0x00 },
	{ 0x31a5, 0x00 },
	{ 0x31a6, 0x00 },
	{ 0x560f, 0xff },
	{ 0x5856, 0x08 },
	{ 0x58d0, 0x10 },
	{ 0x734a, 0x01 },
	{ 0x734f, 0x2b },
	{ 0x7441, 0x55 },
	{ 0x7914, 0x03 },
	{ 0x7928, 0x04 },
	{ 0x7929, 0x04 },
	{ 0x793f, 0x03 },
	{ 0xbc7b, 0x18 },
	{ 0x0344, 0x00 },
	{ 0x0345, 0x00 },
	{ 0x0346, 0x00 },
	{ 0x0347, 0x00 },
	{ 0x0348, 0x0f },
	{ 0x0349, 0xbf },
	{ 0x034a, 0x0b },
	{ 0x034b, 0xcf },
	{ 0x034c, 0x07 },
	{ 0x034d, 0xe0 },
	{ 0x034e, 0x05 },
	{ 0x034f, 0xe8 },
	{ 0x0408, 0x00 },
	{ 0x0409, 0x00 },
	{ 0x040a, 0x00 },
	{ 0x040b, 0x00 },
	{ 0x040c, 0x07 },
	{ 0x040d, 0xe0 },
	{ 0x040e, 0x05 },
	{ 0x040f, 0xe8 },
	{ 0x0301, 0x03 },
	{ 0x0303, 0x02 },
	{ 0x0305, 0x04 },
	{ 0x0306, 0x00 },
	{ 0x0307, 0x46 },
	{ 0x0309, 0x0a },
	{ 0x030b, 0x02 },
	{ 0x030d, 0x04 },
	{ 0x030e, 0x00 },
	{ 0x030f, 0xe1 },
	{ 0x0310, 0x01 },
	{ 0x0202, 0x0b },
	{ 0x0203, 0x88 },
	{ 0x0224, 0x01 },
	{ 0x0225, 0xf4 },
	{ 0x0204, 0x00 },
	{ 0x0205, 0x00 },
	{ 0x0216, 0x00 },
	{ 0x0217, 0x00 },
	{ 0x020e, 0x01 },
	{ 0x020f, 0x00 },
	{ 0x0226, 0x01 },
	{ 0x0227, 0x00 },
};

static const struct imx363_mode imx363_modes[] = {
	{
		.width = 4032,
		.height = 3024,
		.hts = 8820,
		.vts = 3168,
		.link_freq_idx = 1,
		.pixel_rate = IMX363_PIXEL_RATE_840MHZ,
		.regs = imx363_mode_4032x3024,
		.num_regs = ARRAY_SIZE(imx363_mode_4032x3024),
	},
	{
		.width = 2016,
		.height = 1512,
		.hts = 3144,
		.vts = 2968,
		.link_freq_idx = 0,
		.pixel_rate = IMX363_PIXEL_RATE_280MHZ,
		.regs = imx363_mode_2016x1512,
		.num_regs = ARRAY_SIZE(imx363_mode_2016x1512),
	},
};

struct imx363 {
	struct i2c_client *client;
	struct v4l2_subdev sd;
	struct media_pad pad;

	struct clk *xclk;
	struct regulator_bulk_data supplies[ARRAY_SIZE(imx363_supply_names)];
	struct gpio_desc *reset_gpio;

	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;

	struct mutex lock;
	const struct imx363_mode *cur_mode;
	bool streaming;
};

static inline struct imx363 *to_imx363(struct v4l2_subdev *sd)
{
	return container_of(sd, struct imx363, sd);
}

static int imx363_read_reg(struct imx363 *imx, u16 reg, u32 len, u32 *val)
{
	u8 reg_buf[2];
	u8 data_buf[2] = {};
	struct i2c_msg msgs[2];
	int ret;

	put_unaligned_be16(reg, reg_buf);
	msgs[0].addr = imx->client->addr;
	msgs[0].flags = 0;
	msgs[0].len = sizeof(reg_buf);
	msgs[0].buf = reg_buf;

	msgs[1].addr = imx->client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = data_buf;

	ret = i2c_transfer(imx->client->adapter, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;

	*val = len == 2 ? get_unaligned_be16(data_buf) : data_buf[0];
	return 0;
}

static int imx363_write_reg(struct imx363 *imx, u16 reg, u32 len, u32 val)
{
	u8 buf[4];
	int ret;

	put_unaligned_be16(reg, buf);
	if (len == 1)
		buf[2] = val & 0xff;
	else
		put_unaligned_be16(val, &buf[2]);

	ret = i2c_master_send(imx->client, buf, 2 + len);
	if (ret != 2 + (int)len)
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int imx363_write_table(struct imx363 *imx,
			      const struct imx363_reg *regs, u32 count)
{
	u32 i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = imx363_write_reg(imx, regs[i].addr, 1, regs[i].val);
		if (ret) {
			dev_err(&imx->client->dev,
				"reg 0x%04x=0x%02x failed: %d\n",
				regs[i].addr, regs[i].val, ret);
			return ret;
		}
	}

	return 0;
}

static int imx363_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx363 *imx = to_imx363(sd);
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(imx363_supply_names),
				    imx->supplies);
	if (ret)
		return ret;

	usleep_range(1000, 2000);

	ret = clk_prepare_enable(imx->xclk);
	if (ret)
		goto err_reg;

	usleep_range(1000, 2000);

	if (imx->reset_gpio) {
		gpiod_set_value_cansleep(imx->reset_gpio, 1);
		usleep_range(2000, 3000);
		gpiod_set_value_cansleep(imx->reset_gpio, 0);
		usleep_range(5000, 8000);
	}

	return 0;

err_reg:
	regulator_bulk_disable(ARRAY_SIZE(imx363_supply_names), imx->supplies);
	return ret;
}

static int imx363_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx363 *imx = to_imx363(sd);

	if (imx->reset_gpio)
		gpiod_set_value_cansleep(imx->reset_gpio, 1);
	clk_disable_unprepare(imx->xclk);
	regulator_bulk_disable(ARRAY_SIZE(imx363_supply_names), imx->supplies);
	return 0;
}

static int imx363_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx363 *imx = container_of(ctrl->handler, struct imx363, ctrls);
	int ret = 0;

	if (!pm_runtime_get_if_in_use(&imx->client->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = imx363_write_reg(imx, IMX363_REG_ANALOG_GAIN, 2,
				       ctrl->val);
		break;
	case V4L2_CID_EXPOSURE:
		ret = imx363_write_reg(imx, IMX363_REG_COARSE_INT, 2,
				       ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = imx363_write_reg(imx, IMX363_REG_FRAME_LENGTH, 2,
				       imx->cur_mode->height + ctrl->val);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(&imx->client->dev);
	return ret;
}

static const struct v4l2_ctrl_ops imx363_ctrl_ops = {
	.s_ctrl = imx363_set_ctrl,
};

static int imx363_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *fmt =
		v4l2_subdev_state_get_format(state, 0);

	fmt->width = imx363_modes[0].width;
	fmt->height = imx363_modes[0].height;
	fmt->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	return 0;
}

static int imx363_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	return 0;
}

static int imx363_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(imx363_modes))
		return -EINVAL;
	if (fse->code != MEDIA_BUS_FMT_SRGGB10_1X10)
		return -EINVAL;

	fse->min_width = imx363_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = imx363_modes[fse->index].height;
	fse->max_height = fse->min_height;
	return 0;
}

static int imx363_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *fmt)
{
	struct imx363 *imx = to_imx363(sd);
	const struct imx363_mode *mode;
	struct v4l2_mbus_framefmt *mf;

	mode = v4l2_find_nearest_size(imx363_modes, ARRAY_SIZE(imx363_modes),
				      width, height,
				      fmt->format.width, fmt->format.height);

	fmt->format.width = mode->width;
	fmt->format.height = mode->height;
	fmt->format.code = MEDIA_BUS_FMT_SRGGB10_1X10;
	fmt->format.field = V4L2_FIELD_NONE;
	fmt->format.colorspace = V4L2_COLORSPACE_RAW;

	mf = v4l2_subdev_state_get_format(state, fmt->pad);
	*mf = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		mutex_lock(&imx->lock);
		imx->cur_mode = mode;
		__v4l2_ctrl_modify_range(imx->pixel_rate,
					 mode->pixel_rate, mode->pixel_rate,
					 1, mode->pixel_rate);
		imx->link_freq->val = mode->link_freq_idx;
		imx->link_freq->cur.val = mode->link_freq_idx;
		__v4l2_ctrl_modify_range(imx->hblank,
					 mode->hts - mode->width,
					 mode->hts - mode->width, 1,
					 mode->hts - mode->width);
		__v4l2_ctrl_modify_range(imx->vblank,
					 mode->vts - mode->height,
					 0xffff - mode->height, 1,
					 mode->vts - mode->height);
		mutex_unlock(&imx->lock);
	}

	return 0;
}

static int imx363_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct imx363 *imx = to_imx363(sd);
	int ret = 0;

	mutex_lock(&imx->lock);
	if (imx->streaming == !!enable)
		goto out;

	if (enable) {
		ret = pm_runtime_resume_and_get(&imx->client->dev);
		if (ret)
			goto out;

		ret = imx363_write_table(imx, imx363_init_regs,
					 ARRAY_SIZE(imx363_init_regs));
		if (ret)
			goto err_pm;

		ret = imx363_write_table(imx, imx->cur_mode->regs,
					 imx->cur_mode->num_regs);
		if (ret)
			goto err_pm;

		ret = __v4l2_ctrl_handler_setup(&imx->ctrls);
		if (ret)
			goto err_pm;

		ret = imx363_write_reg(imx, IMX363_REG_MODE_SELECT, 1,
				       IMX363_MODE_STREAMING);
		if (ret)
			goto err_pm;

		imx->streaming = true;
	} else {
		imx363_write_reg(imx, IMX363_REG_MODE_SELECT, 1,
				 IMX363_MODE_STANDBY);
		pm_runtime_put(&imx->client->dev);
		imx->streaming = false;
	}

out:
	mutex_unlock(&imx->lock);
	return ret;

err_pm:
	pm_runtime_put(&imx->client->dev);
	mutex_unlock(&imx->lock);
	return ret;
}

static const struct v4l2_subdev_video_ops imx363_video_ops = {
	.s_stream = imx363_set_stream,
};

static const struct v4l2_subdev_pad_ops imx363_pad_ops = {
	.enum_mbus_code = imx363_enum_mbus_code,
	.enum_frame_size = imx363_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = imx363_set_fmt,
};

static const struct v4l2_subdev_ops imx363_subdev_ops = {
	.video = &imx363_video_ops,
	.pad = &imx363_pad_ops,
};

static const struct v4l2_subdev_internal_ops imx363_internal_ops = {
	.init_state = imx363_init_state,
};

static int imx363_init_controls(struct imx363 *imx)
{
	struct v4l2_ctrl_handler *hdl = &imx->ctrls;
	const struct imx363_mode *mode = imx->cur_mode;

	v4l2_ctrl_handler_init(hdl, 6);

	imx->pixel_rate = v4l2_ctrl_new_std(hdl, &imx363_ctrl_ops,
					    V4L2_CID_PIXEL_RATE,
					    IMX363_PIXEL_RATE_280MHZ,
					    IMX363_PIXEL_RATE_840MHZ, 1,
					    mode->pixel_rate);
	imx->link_freq = v4l2_ctrl_new_int_menu(hdl, &imx363_ctrl_ops,
						V4L2_CID_LINK_FREQ,
						ARRAY_SIZE(imx363_link_freq_menu) - 1,
						mode->link_freq_idx,
						imx363_link_freq_menu);
	if (imx->link_freq)
		imx->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx->hblank = v4l2_ctrl_new_std(hdl, &imx363_ctrl_ops,
					V4L2_CID_HBLANK,
					mode->hts - mode->width,
					mode->hts - mode->width, 1,
					mode->hts - mode->width);
	if (imx->hblank)
		imx->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx->vblank = v4l2_ctrl_new_std(hdl, &imx363_ctrl_ops,
					V4L2_CID_VBLANK,
					mode->vts - mode->height,
					0xffff - mode->height, 1,
					mode->vts - mode->height);
	imx->exposure = v4l2_ctrl_new_std(hdl, &imx363_ctrl_ops,
					  V4L2_CID_EXPOSURE,
					  4, mode->vts - 10, 1, 1024);
	imx->gain = v4l2_ctrl_new_std(hdl, &imx363_ctrl_ops,
				      V4L2_CID_ANALOGUE_GAIN,
				      0, 512, 1, 64);

	if (hdl->error)
		return hdl->error;

	imx->sd.ctrl_handler = hdl;
	return 0;
}

static int imx363_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct imx363 *imx;
	u32 chip_id = 0;
	unsigned int i;
	int ret;

	imx = devm_kzalloc(dev, sizeof(*imx), GFP_KERNEL);
	if (!imx)
		return -ENOMEM;

	imx->client = client;
	imx->cur_mode = &imx363_modes[0];
	mutex_init(&imx->lock);

	imx->xclk = devm_clk_get(dev, NULL);
	if (IS_ERR(imx->xclk))
		return dev_err_probe(dev, PTR_ERR(imx->xclk), "failed to get xclk\n");

	clk_set_rate(imx->xclk, IMX363_EXTCLK_FREQ);

	for (i = 0; i < ARRAY_SIZE(imx363_supply_names); i++)
		imx->supplies[i].supply = imx363_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(imx363_supply_names),
				      imx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	imx->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(imx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(imx->reset_gpio),
				     "failed to get reset gpio\n");

	v4l2_i2c_subdev_init(&imx->sd, client, &imx363_subdev_ops);
	imx->sd.internal_ops = &imx363_internal_ops;
	imx->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;

	ret = imx363_power_on(dev);
	if (ret)
		return dev_err_probe(dev, ret, "power on failed\n");

	ret = imx363_read_reg(imx, IMX363_REG_CHIP_ID, 2, &chip_id);
	if (ret) {
		dev_err(dev, "failed to read chip id: %d\n", ret);
		goto err_power;
	}
	if (chip_id != IMX363_CHIP_ID) {
		dev_err(dev, "unexpected chip id: 0x%04x (expected 0x%04x)\n",
			chip_id, IMX363_CHIP_ID);
		ret = -ENODEV;
		goto err_power;
	}

	dev_info(dev, "detected Sony IMX363 (chip id 0x%04x)\n", chip_id);

	ret = imx363_init_controls(imx);
	if (ret)
		goto err_ctrl;

	imx->pad.flags = MEDIA_PAD_FL_SOURCE;
	imx->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	ret = media_entity_pads_init(&imx->sd.entity, 1, &imx->pad);
	if (ret)
		goto err_ctrl;

	ret = v4l2_subdev_init_finalize(&imx->sd);
	if (ret)
		goto err_entity;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	ret = v4l2_async_register_subdev_sensor(&imx->sd);
	if (ret)
		goto err_pm;

	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&imx->sd);
err_entity:
	media_entity_cleanup(&imx->sd.entity);
err_ctrl:
	v4l2_ctrl_handler_free(&imx->ctrls);
err_power:
	imx363_power_off(dev);
	return ret;
}

static void imx363_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx363 *imx = to_imx363(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&imx->ctrls);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		imx363_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(imx363_pm_ops, imx363_power_off,
				 imx363_power_on, NULL);

static const struct of_device_id imx363_of_match[] = {
	{ .compatible = "sony,imx363" },
	{}
};
MODULE_DEVICE_TABLE(of, imx363_of_match);

static struct i2c_driver imx363_i2c_driver = {
	.driver = {
		.name = "imx363",
		.of_match_table = imx363_of_match,
		.pm = pm_ptr(&imx363_pm_ops),
	},
	.probe = imx363_probe,
	.remove = imx363_remove,
};
module_i2c_driver(imx363_i2c_driver);

MODULE_DESCRIPTION("Sony IMX363 camera sensor driver");
MODULE_LICENSE("GPL");
