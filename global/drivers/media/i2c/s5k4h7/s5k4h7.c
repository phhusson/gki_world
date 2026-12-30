// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S5K4H7 8MP RAW10 MIPI CSI-2 image sensor driver.
 *
 * Register tables extracted from F(x)tec Pro1 (QX1000) vendor
 * libmmcamera_s5k4h7yx.so (24 MHz EXTCLK, 2-lane CSI-2, 0x10 7-bit I2C).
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

#define S5K4H7_REG_CHIP_ID		0x0000
#define S5K4H7_CHIP_ID			0x487b

#define S5K4H7_REG_MODE_SELECT		0x0100
#define S5K4H7_MODE_STANDBY		0x00
#define S5K4H7_MODE_STREAMING		0x01

#define S5K4H7_REG_COARSE_INT		0x0202
#define S5K4H7_REG_ANALOG_GAIN		0x0204
#define S5K4H7_REG_FRAME_LENGTH		0x0340
#define S5K4H7_REG_LINE_LENGTH		0x0342

#define S5K4H7_EXTCLK_FREQ		24000000
#define S5K4H7_LINK_FREQ_450MHZ		450000000ULL
#define S5K4H7_LINK_FREQ_576MHZ		576000000ULL
#define S5K4H7_PIXEL_RATE_280MHZ	280000000ULL
#define S5K4H7_PIXEL_RATE_316MHZ	316000000ULL
#define S5K4H7_NATIVE_WIDTH		3264
#define S5K4H7_NATIVE_HEIGHT		2448

struct s5k4h7_reg {
	u16 addr;
	u8 val;
};

struct s5k4h7_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts;
	u32 link_freq_idx;
	u64 pixel_rate;
	const struct s5k4h7_reg *regs;
	u32 num_regs;
};

static const char * const s5k4h7_supply_names[] = {
	"vio",
	"vana",
	"vdig",
};

static const s64 s5k4h7_link_freq_menu[] = {
	S5K4H7_LINK_FREQ_450MHZ,
	S5K4H7_LINK_FREQ_576MHZ,
};

static const struct s5k4h7_reg s5k4h7_init_regs[] = {
	{ 0x0100, 0x00 },
	{ 0x0101, 0x03 },
	{ 0x0b05, 0x01 },
	{ 0x3074, 0x06 },
	{ 0x3075, 0x2f },
	{ 0x308a, 0x20 },
	{ 0x308b, 0x08 },
	{ 0x308c, 0x0b },
	{ 0x3081, 0x07 },
	{ 0x307b, 0x85 },
	{ 0x307a, 0x0a },
	{ 0x3079, 0x0a },
	{ 0x306e, 0x71 },
	{ 0x306f, 0x28 },
	{ 0x301f, 0x20 },
	{ 0x306b, 0x9a },
	{ 0x3091, 0x1f },
	{ 0x30c4, 0x06 },
	{ 0x3200, 0x09 },
	{ 0x306a, 0x79 },
	{ 0x30b0, 0xff },
	{ 0x306d, 0x08 },
	{ 0x3080, 0x00 },
	{ 0x3929, 0x3f },
	{ 0x3084, 0x16 },
	{ 0x3070, 0x0f },
	{ 0x3b45, 0x01 },
	{ 0x30c2, 0x05 },
	{ 0x3069, 0x87 },
	{ 0x3924, 0x7f },
	{ 0x3925, 0xfd },
	{ 0x3c08, 0xff },
	{ 0x3c09, 0xff },
	{ 0x3c31, 0xff },
	{ 0x3c32, 0xff },
};

static const struct s5k4h7_reg s5k4h7_mode_3024x2268[] = {
	{ 0x0100, 0x00 },
	{ 0x0136, 0x18 },
	{ 0x0137, 0x00 },
	{ 0x0305, 0x06 },
	{ 0x0306, 0x00 },
	{ 0x0307, 0x9e },
	{ 0x030d, 0x06 },
	{ 0x030e, 0x01 },
	{ 0x030f, 0x20 },
	{ 0x3c1f, 0x00 },
	{ 0x3c17, 0x00 },
	{ 0x3c1c, 0x05 },
	{ 0x3c1d, 0x15 },
	{ 0x0301, 0x04 },
	{ 0x0820, 0x04 },
	{ 0x0821, 0x80 },
	{ 0x0822, 0x00 },
	{ 0x0823, 0x00 },
	{ 0x0112, 0x0a },
	{ 0x0113, 0x0a },
	{ 0x0114, 0x01 },
	{ 0x3906, 0x00 },
	{ 0x0344, 0x00 },
	{ 0x0345, 0x80 },
	{ 0x0346, 0x00 },
	{ 0x0347, 0x62 },
	{ 0x0348, 0x0c },
	{ 0x0349, 0x4f },
	{ 0x034a, 0x09 },
	{ 0x034b, 0x3d },
	{ 0x034c, 0x0b },
	{ 0x034d, 0xd0 },
	{ 0x034e, 0x08 },
	{ 0x034f, 0xdc },
	{ 0x0900, 0x00 },
	{ 0x0901, 0x00 },
	{ 0x0381, 0x01 },
	{ 0x0383, 0x01 },
	{ 0x0385, 0x01 },
	{ 0x0387, 0x01 },
	{ 0x0101, 0x00 },
	{ 0x0340, 0x09 },
	{ 0x0341, 0x30 },
	{ 0x0342, 0x11 },
	{ 0x0343, 0x80 },
	{ 0x0200, 0x10 },
	{ 0x0201, 0xf0 },
	{ 0x0202, 0x00 },
	{ 0x0203, 0x02 },
	{ 0x3400, 0x01 },
};

static const struct s5k4h7_reg s5k4h7_mode_1512x1134[] = {
	{ 0x0100, 0x00 },
	{ 0x0136, 0x18 },
	{ 0x0137, 0x00 },
	{ 0x0305, 0x06 },
	{ 0x0306, 0x00 },
	{ 0x0307, 0x8c },
	{ 0x030d, 0x06 },
	{ 0x030e, 0x00 },
	{ 0x030f, 0xe1 },
	{ 0x3c1f, 0x00 },
	{ 0x3c17, 0x00 },
	{ 0x3c1c, 0x05 },
	{ 0x3c1d, 0x15 },
	{ 0x0301, 0x04 },
	{ 0x0820, 0x03 },
	{ 0x0821, 0x84 },
	{ 0x0822, 0x00 },
	{ 0x0823, 0x00 },
	{ 0x0112, 0x0a },
	{ 0x0113, 0x0a },
	{ 0x0114, 0x01 },
	{ 0x3906, 0x00 },
	{ 0x0344, 0x00 },
	{ 0x0345, 0x80 },
	{ 0x0346, 0x00 },
	{ 0x0347, 0x62 },
	{ 0x0348, 0x0c },
	{ 0x0349, 0x4f },
	{ 0x034a, 0x09 },
	{ 0x034b, 0x3d },
	{ 0x034c, 0x05 },
	{ 0x034d, 0xe8 },
	{ 0x034e, 0x04 },
	{ 0x034f, 0x6e },
	{ 0x0900, 0x01 },
	{ 0x0901, 0x22 },
	{ 0x0381, 0x01 },
	{ 0x0383, 0x01 },
	{ 0x0385, 0x01 },
	{ 0x0387, 0x03 },
	{ 0x0101, 0x00 },
	{ 0x0340, 0x09 },
	{ 0x0341, 0xe2 },
	{ 0x0342, 0x0e },
	{ 0x0343, 0x68 },
	{ 0x0200, 0x0d },
	{ 0x0201, 0xd8 },
	{ 0x0202, 0x00 },
	{ 0x0203, 0x02 },
	{ 0x3400, 0x01 },
};

static const struct s5k4h7_mode s5k4h7_modes[] = {
	{
		.width = 3024,
		.height = 2268,
		.hts = 4480,
		.vts = 2352,
		.link_freq_idx = 1,
		.pixel_rate = S5K4H7_PIXEL_RATE_316MHZ,
		.regs = s5k4h7_mode_3024x2268,
		.num_regs = ARRAY_SIZE(s5k4h7_mode_3024x2268),
	},
	{
		.width = 1512,
		.height = 1134,
		.hts = 3688,
		.vts = 2530,
		.link_freq_idx = 0,
		.pixel_rate = S5K4H7_PIXEL_RATE_280MHZ,
		.regs = s5k4h7_mode_1512x1134,
		.num_regs = ARRAY_SIZE(s5k4h7_mode_1512x1134),
	},
};

struct s5k4h7 {
	struct i2c_client *client;
	struct v4l2_subdev sd;
	struct media_pad pad;

	struct clk *xclk;
	struct regulator_bulk_data supplies[ARRAY_SIZE(s5k4h7_supply_names)];
	struct gpio_desc *reset_gpio;
	struct gpio_desc *vdig_en_gpio;

	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;

	struct mutex lock;
	const struct s5k4h7_mode *cur_mode;
	bool streaming;
};

static inline struct s5k4h7 *to_s5k4h7(struct v4l2_subdev *sd)
{
	return container_of(sd, struct s5k4h7, sd);
}

static int s5k4h7_read_reg(struct s5k4h7 *s5k, u16 reg, u32 len, u32 *val)
{
	u8 reg_buf[2];
	u8 data_buf[2] = {};
	struct i2c_msg msgs[2];
	int ret;

	put_unaligned_be16(reg, reg_buf);
	msgs[0].addr = s5k->client->addr;
	msgs[0].flags = 0;
	msgs[0].len = sizeof(reg_buf);
	msgs[0].buf = reg_buf;

	msgs[1].addr = s5k->client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = data_buf;

	ret = i2c_transfer(s5k->client->adapter, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;

	*val = len == 2 ? get_unaligned_be16(data_buf) : data_buf[0];
	return 0;
}

static int s5k4h7_write_reg(struct s5k4h7 *s5k, u16 reg, u32 len, u32 val)
{
	u8 buf[4];
	int ret;

	put_unaligned_be16(reg, buf);
	if (len == 1)
		buf[2] = val & 0xff;
	else
		put_unaligned_be16(val, &buf[2]);

	ret = i2c_master_send(s5k->client, buf, 2 + len);
	if (ret != 2 + (int)len)
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int s5k4h7_write_table(struct s5k4h7 *s5k,
			      const struct s5k4h7_reg *regs, u32 count)
{
	u32 i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = s5k4h7_write_reg(s5k, regs[i].addr, 1, regs[i].val);
		if (ret) {
			dev_err(&s5k->client->dev,
				"reg 0x%04x=0x%02x failed: %d\n",
				regs[i].addr, regs[i].val, ret);
			return ret;
		}
	}

	return 0;
}

static int s5k4h7_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k4h7 *s5k = to_s5k4h7(sd);
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(s5k4h7_supply_names),
				    s5k->supplies);
	if (ret)
		return ret;

	if (s5k->vdig_en_gpio)
		gpiod_set_value_cansleep(s5k->vdig_en_gpio, 1);

	usleep_range(1000, 2000);

	ret = clk_prepare_enable(s5k->xclk);
	if (ret)
		goto err_reg;

	usleep_range(1000, 2000);

	if (s5k->reset_gpio) {
		gpiod_set_value_cansleep(s5k->reset_gpio, 1);
		usleep_range(2000, 3000);
		gpiod_set_value_cansleep(s5k->reset_gpio, 0);
		usleep_range(5000, 6000);
	}

	return 0;

err_reg:
	if (s5k->vdig_en_gpio)
		gpiod_set_value_cansleep(s5k->vdig_en_gpio, 0);
	regulator_bulk_disable(ARRAY_SIZE(s5k4h7_supply_names), s5k->supplies);
	return ret;
}

static int s5k4h7_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k4h7 *s5k = to_s5k4h7(sd);

	if (s5k->reset_gpio)
		gpiod_set_value_cansleep(s5k->reset_gpio, 1);
	clk_disable_unprepare(s5k->xclk);
	if (s5k->vdig_en_gpio)
		gpiod_set_value_cansleep(s5k->vdig_en_gpio, 0);
	regulator_bulk_disable(ARRAY_SIZE(s5k4h7_supply_names), s5k->supplies);
	return 0;
}

static int s5k4h7_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct s5k4h7 *s5k = container_of(ctrl->handler, struct s5k4h7, ctrls);
	int ret = 0;

	if (!pm_runtime_get_if_in_use(&s5k->client->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = s5k4h7_write_reg(s5k, S5K4H7_REG_ANALOG_GAIN, 2,
				       ctrl->val);
		break;
	case V4L2_CID_EXPOSURE:
		ret = s5k4h7_write_reg(s5k, S5K4H7_REG_COARSE_INT, 2,
				       ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = s5k4h7_write_reg(s5k, S5K4H7_REG_FRAME_LENGTH, 2,
				       s5k->cur_mode->height + ctrl->val);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(&s5k->client->dev);
	return ret;
}

static const struct v4l2_ctrl_ops s5k4h7_ctrl_ops = {
	.s_ctrl = s5k4h7_set_ctrl,
};

static int s5k4h7_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *fmt =
		v4l2_subdev_state_get_format(state, 0);

	fmt->width = s5k4h7_modes[0].width;
	fmt->height = s5k4h7_modes[0].height;
	fmt->code = MEDIA_BUS_FMT_SGRBG10_1X10;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	return 0;
}

static int s5k4h7_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SGRBG10_1X10;
	return 0;
}

static int s5k4h7_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(s5k4h7_modes))
		return -EINVAL;
	if (fse->code != MEDIA_BUS_FMT_SGRBG10_1X10)
		return -EINVAL;

	fse->min_width = s5k4h7_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = s5k4h7_modes[fse->index].height;
	fse->max_height = fse->min_height;
	return 0;
}

static int s5k4h7_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *fmt)
{
	struct s5k4h7 *s5k = to_s5k4h7(sd);
	const struct s5k4h7_mode *mode;
	struct v4l2_mbus_framefmt *mf;

	mode = v4l2_find_nearest_size(s5k4h7_modes, ARRAY_SIZE(s5k4h7_modes),
				      width, height,
				      fmt->format.width, fmt->format.height);

	fmt->format.width = mode->width;
	fmt->format.height = mode->height;
	fmt->format.code = MEDIA_BUS_FMT_SGRBG10_1X10;
	fmt->format.field = V4L2_FIELD_NONE;
	fmt->format.colorspace = V4L2_COLORSPACE_RAW;

	mf = v4l2_subdev_state_get_format(state, fmt->pad);
	*mf = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		mutex_lock(&s5k->lock);
		s5k->cur_mode = mode;
		__v4l2_ctrl_modify_range(s5k->pixel_rate,
					 mode->pixel_rate, mode->pixel_rate,
					 1, mode->pixel_rate);
		s5k->link_freq->val = mode->link_freq_idx;
		s5k->link_freq->cur.val = mode->link_freq_idx;
		__v4l2_ctrl_modify_range(s5k->hblank,
					 mode->hts - mode->width,
					 mode->hts - mode->width, 1,
					 mode->hts - mode->width);
		__v4l2_ctrl_modify_range(s5k->vblank,
					 mode->vts - mode->height,
					 0xffff - mode->height, 1,
					 mode->vts - mode->height);
		mutex_unlock(&s5k->lock);
	}

	return 0;
}

static int s5k4h7_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct s5k4h7 *s5k = to_s5k4h7(sd);
	int ret = 0;

	mutex_lock(&s5k->lock);
	if (s5k->streaming == !!enable)
		goto out;

	if (enable) {
		ret = pm_runtime_resume_and_get(&s5k->client->dev);
		if (ret)
			goto out;

		ret = s5k4h7_write_table(s5k, s5k4h7_init_regs,
					 ARRAY_SIZE(s5k4h7_init_regs));
		if (ret)
			goto err_pm;

		ret = s5k4h7_write_table(s5k, s5k->cur_mode->regs,
					 s5k->cur_mode->num_regs);
		if (ret)
			goto err_pm;

		ret = __v4l2_ctrl_handler_setup(&s5k->ctrls);
		if (ret)
			goto err_pm;

		ret = s5k4h7_write_reg(s5k, S5K4H7_REG_MODE_SELECT, 1,
				       S5K4H7_MODE_STREAMING);
		if (ret)
			goto err_pm;

		s5k->streaming = true;
	} else {
		s5k4h7_write_reg(s5k, S5K4H7_REG_MODE_SELECT, 1,
				 S5K4H7_MODE_STANDBY);
		pm_runtime_put(&s5k->client->dev);
		s5k->streaming = false;
	}

out:
	mutex_unlock(&s5k->lock);
	return ret;

err_pm:
	pm_runtime_put(&s5k->client->dev);
	mutex_unlock(&s5k->lock);
	return ret;
}

static const struct v4l2_subdev_video_ops s5k4h7_video_ops = {
	.s_stream = s5k4h7_set_stream,
};

static const struct v4l2_subdev_pad_ops s5k4h7_pad_ops = {
	.enum_mbus_code = s5k4h7_enum_mbus_code,
	.enum_frame_size = s5k4h7_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = s5k4h7_set_fmt,
};

static const struct v4l2_subdev_ops s5k4h7_subdev_ops = {
	.video = &s5k4h7_video_ops,
	.pad = &s5k4h7_pad_ops,
};

static const struct v4l2_subdev_internal_ops s5k4h7_internal_ops = {
	.init_state = s5k4h7_init_state,
};

static int s5k4h7_init_controls(struct s5k4h7 *s5k)
{
	struct v4l2_ctrl_handler *hdl = &s5k->ctrls;
	const struct s5k4h7_mode *mode = s5k->cur_mode;

	v4l2_ctrl_handler_init(hdl, 6);

	s5k->pixel_rate = v4l2_ctrl_new_std(hdl, &s5k4h7_ctrl_ops,
					    V4L2_CID_PIXEL_RATE,
					    S5K4H7_PIXEL_RATE_280MHZ,
					    S5K4H7_PIXEL_RATE_316MHZ, 1,
					    mode->pixel_rate);
	s5k->link_freq = v4l2_ctrl_new_int_menu(hdl, &s5k4h7_ctrl_ops,
						V4L2_CID_LINK_FREQ,
						ARRAY_SIZE(s5k4h7_link_freq_menu) - 1,
						mode->link_freq_idx,
						s5k4h7_link_freq_menu);
	if (s5k->link_freq)
		s5k->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s5k->hblank = v4l2_ctrl_new_std(hdl, &s5k4h7_ctrl_ops,
					V4L2_CID_HBLANK,
					mode->hts - mode->width,
					mode->hts - mode->width, 1,
					mode->hts - mode->width);
	if (s5k->hblank)
		s5k->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s5k->vblank = v4l2_ctrl_new_std(hdl, &s5k4h7_ctrl_ops,
					V4L2_CID_VBLANK,
					mode->vts - mode->height,
					0xffff - mode->height, 1,
					mode->vts - mode->height);
	s5k->exposure = v4l2_ctrl_new_std(hdl, &s5k4h7_ctrl_ops,
					  V4L2_CID_EXPOSURE,
					  2, mode->vts - 4, 1, 1024);
	s5k->gain = v4l2_ctrl_new_std(hdl, &s5k4h7_ctrl_ops,
				      V4L2_CID_ANALOGUE_GAIN,
				      32, 512, 1, 64);

	if (hdl->error)
		return hdl->error;

	s5k->sd.ctrl_handler = hdl;
	return 0;
}

static int s5k4h7_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct s5k4h7 *s5k;
	u32 chip_id = 0;
	unsigned int i;
	int ret;

	s5k = devm_kzalloc(dev, sizeof(*s5k), GFP_KERNEL);
	if (!s5k)
		return -ENOMEM;

	s5k->client = client;
	s5k->cur_mode = &s5k4h7_modes[0];
	mutex_init(&s5k->lock);

	s5k->xclk = devm_clk_get(dev, NULL);
	if (IS_ERR(s5k->xclk))
		return dev_err_probe(dev, PTR_ERR(s5k->xclk), "failed to get xclk\n");

	clk_set_rate(s5k->xclk, S5K4H7_EXTCLK_FREQ);

	for (i = 0; i < ARRAY_SIZE(s5k4h7_supply_names); i++)
		s5k->supplies[i].supply = s5k4h7_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(s5k4h7_supply_names),
				      s5k->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	s5k->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(s5k->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(s5k->reset_gpio),
				     "failed to get reset gpio\n");

	s5k->vdig_en_gpio = devm_gpiod_get_optional(dev, "vdig-en",
						    GPIOD_OUT_LOW);
	if (IS_ERR(s5k->vdig_en_gpio))
		return dev_err_probe(dev, PTR_ERR(s5k->vdig_en_gpio),
				     "failed to get vdig-en gpio\n");

	v4l2_i2c_subdev_init(&s5k->sd, client, &s5k4h7_subdev_ops);
	s5k->sd.internal_ops = &s5k4h7_internal_ops;
	s5k->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;

	ret = s5k4h7_power_on(dev);
	if (ret)
		return dev_err_probe(dev, ret, "power on failed\n");

	ret = s5k4h7_read_reg(s5k, S5K4H7_REG_CHIP_ID, 2, &chip_id);
	if (ret) {
		dev_err(dev, "failed to read chip id: %d\n", ret);
		goto err_power;
	}
	if (chip_id != S5K4H7_CHIP_ID) {
		dev_err(dev, "unexpected chip id: 0x%04x (expected 0x%04x)\n",
			chip_id, S5K4H7_CHIP_ID);
		ret = -ENODEV;
		goto err_power;
	}
	dev_info(dev, "detected Samsung S5K4H7 (chip id 0x%04x)\n", chip_id);

	ret = s5k4h7_init_controls(s5k);
	if (ret)
		goto err_ctrl;

	s5k->pad.flags = MEDIA_PAD_FL_SOURCE;
	s5k->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	ret = media_entity_pads_init(&s5k->sd.entity, 1, &s5k->pad);
	if (ret)
		goto err_ctrl;

	ret = v4l2_subdev_init_finalize(&s5k->sd);
	if (ret)
		goto err_entity;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	ret = v4l2_async_register_subdev_sensor(&s5k->sd);
	if (ret)
		goto err_pm;

	return 0;

err_pm:
	pm_runtime_disable(dev);
	v4l2_subdev_cleanup(&s5k->sd);
err_entity:
	media_entity_cleanup(&s5k->sd.entity);
err_ctrl:
	v4l2_ctrl_handler_free(&s5k->ctrls);
err_power:
	s5k4h7_power_off(dev);
	return ret;
}

static void s5k4h7_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct s5k4h7 *s5k = to_s5k4h7(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&s5k->ctrls);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		s5k4h7_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(s5k4h7_pm_ops, s5k4h7_power_off,
				 s5k4h7_power_on, NULL);

static const struct of_device_id s5k4h7_of_match[] = {
	{ .compatible = "samsung,s5k4h7" },
	{}
};
MODULE_DEVICE_TABLE(of, s5k4h7_of_match);

static struct i2c_driver s5k4h7_i2c_driver = {
	.driver = {
		.name = "s5k4h7",
		.of_match_table = s5k4h7_of_match,
		.pm = pm_ptr(&s5k4h7_pm_ops),
	},
	.probe = s5k4h7_probe,
	.remove = s5k4h7_remove,
};
module_i2c_driver(s5k4h7_i2c_driver);

MODULE_DESCRIPTION("Samsung S5K4H7 8MP CSI-2 image sensor driver");
MODULE_LICENSE("GPL");
