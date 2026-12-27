// SPDX-License-Identifier: GPL-2.0-only
/*
 * Aptina/onsemi MT9V115 1/13-inch VGA (640x480) YUV422 SoC CMOS sensor
 * with 1-lane MIPI CSI-2 output.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define MT9V115_REG_CHIP_ID		0x0000
#define MT9V115_CHIP_ID			0x2284
#define MT9V115_REG_PLL_DIV		0x0010
#define MT9V115_REG_PLL_P_DIV		0x0012
#define MT9V115_REG_PLL_CTRL		0x0014
#define MT9V115_REG_STANDBY_CTRL	0x0018
#define MT9V115_REG_RESET_MISC		0x001a
#define MT9V115_REG_COMMAND_RW		0x0042
#define MT9V115_REG_ACCESS_CTL_STAT	0x0982
#define MT9V115_REG_LOGICAL_ADDR	0x098e
#define MT9V115_REG_FRAME_LENGTH_LINES	0x300a
#define MT9V115_REG_LINE_LENGTH_PCK	0x300c
#define MT9V115_REG_FINE_CORRECTION	0x3010
#define MT9V115_REG_OUTPUT_FMT_CFG	0x332e
#define MT9V115_REG_OUTPUT_FMT_CTRL2	0x3330
#define MT9V115_REG_TX_CONTROL		0x3c00
#define MT9V115_REG_TXFIFO_TRIG_MARK	0x3c08
#define MT9V115_REG_MIPI_CONTROL	0x3c40
#define MT9V115_REG_MIPI_HS_EXIT_TRAIL	0x3c50
#define MT9V115_REG_MIPI_CLK_POST_PRE	0x3c52
#define MT9V115_REG_MIPI_CLK_TRAIL_ZERO	0x3c54

/* XDMA logical variables (MCU) */
#define MT9V115_VAR_SEQ_CMD		0x8400
#define MT9V115_VAR_FD_TRIGGER		0x9000
#define MT9V115_VAR_STAT_FD_HEIGHT	0x9803
#define MT9V115_VAR_CAM_WIDTH		0xa000
#define MT9V115_VAR_CAM_HEIGHT		0xa002
#define MT9V115_VAR_CAM_FOV_WIDTH	0xa004
#define MT9V115_VAR_AE_TARGET_FDZONE	0xa01a
#define MT9V115_VAR_FD_PERIOD_50HZ	0xa06e
#define MT9V115_VAR_FD_PERIOD_60HZ	0xa070
#define MT9V115_VAR_FD_SEARCH_F1_50	0xa072
#define MT9V115_VAR_FD_SEARCH_F2_50	0xa073
#define MT9V115_VAR_FD_SEARCH_F1_60	0xa074
#define MT9V115_VAR_FD_SEARCH_F2_60	0xa075
#define MT9V115_VAR_FD_MAX_ZONE_50	0xa076
#define MT9V115_VAR_FD_MAX_ZONE_60	0xa078

#define MT9V115_RESET_MISC_PAR_EN	BIT(9)
#define MT9V115_RESET_MISC_MIPI_EN	BIT(10)
#define MT9V115_RESET_MISC_MOD_AAC	BIT(12)

#define MT9V115_STANDBY_STATUS		BIT(14)

struct mt9v115_mode {
	u32 width;
	u32 height;
	u16 fov_width;
};

static const struct mt9v115_mode mt9v115_modes[] = {
	{ .width = 640, .height = 480, .fov_width = 640 }, /* VGA */
	{ .width = 320, .height = 240, .fov_width = 640 }, /* QVGA */
	{ .width = 176, .height = 144, .fov_width = 586 }, /* QCIF */
};

static const u32 mt9v115_mbus_codes[] = {
	MEDIA_BUS_FMT_UYVY8_2X8,
	MEDIA_BUS_FMT_SGRBG10_1X10,
	MEDIA_BUS_FMT_SGRBG8_1X8,
};

struct mt9v115 {
	struct i2c_client *client;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct mutex lock;

	struct clk *xclk;
	struct regulator *vddcsi;
	struct regulator *vcam;
	struct gpio_descs *power_gpios;
	struct gpio_desc *standby_gpio;

	const struct mt9v115_mode *cur_mode;
	u32 mbus_code;
	bool powered;
	bool streaming;
	bool is_aac;
};

static inline struct mt9v115 *to_mt9v115(struct v4l2_subdev *sd)
{
	return container_of(sd, struct mt9v115, sd);
}

static int mt9v115_read16(struct mt9v115 *sensor, u16 reg, u16 *val)
{
	u8 reg_buf[2] = { reg >> 8, reg & 0xff };
	u8 val_buf[2] = { 0, 0 };
	struct i2c_msg msgs[2] = {
		{
			.addr = sensor->client->addr,
			.flags = 0,
			.len = 2,
			.buf = reg_buf,
		},
		{
			.addr = sensor->client->addr,
			.flags = I2C_M_RD,
			.len = 2,
			.buf = val_buf,
		},
	};
	int ret;

	ret = i2c_transfer(sensor->client->adapter, msgs, 2);
	if (ret < 0)
		return ret;
	if (ret != 2)
		return -EIO;

	*val = ((u16)val_buf[0] << 8) | val_buf[1];
	return 0;
}

static int mt9v115_read8(struct mt9v115 *sensor, u16 reg, u8 *val)
{
	u8 reg_buf[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{
			.addr = sensor->client->addr,
			.flags = 0,
			.len = 2,
			.buf = reg_buf,
		},
		{
			.addr = sensor->client->addr,
			.flags = I2C_M_RD,
			.len = 1,
			.buf = val,
		},
	};
	int ret;

	ret = i2c_transfer(sensor->client->adapter, msgs, 2);
	if (ret < 0)
		return ret;
	if (ret != 2)
		return -EIO;

	return 0;
}

static int mt9v115_write16(struct mt9v115 *sensor, u16 reg, u16 val)
{
	u8 buf[4] = { reg >> 8, reg & 0xff, val >> 8, val & 0xff };
	struct i2c_msg msg = {
		.addr = sensor->client->addr,
		.flags = 0,
		.len = 4,
		.buf = buf,
	};
	int ret;

	ret = i2c_transfer(sensor->client->adapter, &msg, 1);
	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EIO;
}

static int mt9v115_write8(struct mt9v115 *sensor, u16 reg, u8 val)
{
	u8 buf[3] = { reg >> 8, reg & 0xff, val };
	struct i2c_msg msg = {
		.addr = sensor->client->addr,
		.flags = 0,
		.len = 3,
		.buf = buf,
	};
	int ret;

	ret = i2c_transfer(sensor->client->adapter, &msg, 1);
	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EIO;
}

static int mt9v115_modify16(struct mt9v115 *sensor, u16 reg, u16 mask, u16 set)
{
	u16 val;
	int ret;

	ret = mt9v115_read16(sensor, reg, &val);
	if (ret)
		return ret;

	val = (val & ~mask) | (set & mask);
	return mt9v115_write16(sensor, reg, val);
}

static int mt9v115_poll_normal_op(struct mt9v115 *sensor)
{
	u16 val = 0;
	int i, ret;

	for (i = 0; i < 100; i++) {
		ret = mt9v115_read16(sensor, MT9V115_REG_STANDBY_CTRL, &val);
		if (ret)
			return ret;
		if (!(val & MT9V115_STANDBY_STATUS))
			return 0;
		msleep(20);
	}

	dev_err(&sensor->client->dev,
		"timeout waiting for normal op (standby_ctrl=0x%04x)\n", val);
	return -ETIMEDOUT;
}

static int mt9v115_wait_seq_cmd(struct mt9v115 *sensor)
{
	u8 val = 0xff;
	int i, ret;

	for (i = 0; i < 20; i++) {
		ret = mt9v115_read8(sensor, MT9V115_VAR_SEQ_CMD, &val);
		if (ret)
			return ret;
		if (val == 0)
			return 0;
		msleep(20);
	}

	dev_err(&sensor->client->dev,
		"timeout waiting for seq_cmd (val=0x%02x)\n", val);
	return -ETIMEDOUT;
}

static int mt9v115_power_on(struct mt9v115 *sensor)
{
	struct device *dev = &sensor->client->dev;
	int ret, i;

	if (sensor->vddcsi) {
		ret = regulator_enable(sensor->vddcsi);
		if (ret) {
			dev_err(dev, "failed to enable vddcsi: %d\n", ret);
			return ret;
		}
	}

	if (sensor->vcam) {
		ret = regulator_enable(sensor->vcam);
		if (ret) {
			dev_err(dev, "failed to enable vcam: %d\n", ret);
			goto err_vddcsi;
		}
		msleep(2);
	}

	if (sensor->power_gpios) {
		for (i = 0; i < sensor->power_gpios->ndescs; i++) {
			gpiod_set_value_cansleep(sensor->power_gpios->desc[i], 1);
			udelay(150);
		}
		msleep(2);
	}

	if (sensor->xclk) {
		ret = clk_prepare_enable(sensor->xclk);
		if (ret) {
			dev_err(dev, "failed to enable xclk: %d\n", ret);
			goto err_power;
		}
	}

	if (sensor->standby_gpio) {
		gpiod_set_value_cansleep(sensor->standby_gpio, 0);
		msleep(5);
	}

	return 0;

err_power:
	if (sensor->power_gpios) {
		for (i = sensor->power_gpios->ndescs - 1; i >= 0; i--)
			gpiod_set_value_cansleep(sensor->power_gpios->desc[i], 0);
	}
	if (sensor->vcam)
		regulator_disable(sensor->vcam);
err_vddcsi:
	if (sensor->vddcsi)
		regulator_disable(sensor->vddcsi);
	return ret;
}

static void mt9v115_power_off(struct mt9v115 *sensor)
{
	int i;

	if (sensor->standby_gpio)
		gpiod_set_value_cansleep(sensor->standby_gpio, 1);

	if (sensor->xclk)
		clk_disable_unprepare(sensor->xclk);

	if (sensor->power_gpios) {
		for (i = sensor->power_gpios->ndescs - 1; i >= 0; i--)
			gpiod_set_value_cansleep(sensor->power_gpios->desc[i], 0);
	}

	if (sensor->vcam)
		regulator_disable(sensor->vcam);

	if (sensor->vddcsi)
		regulator_disable(sensor->vddcsi);
}

static int mt9v115_init_sensor(struct mt9v115 *sensor)
{
	u16 reg = 0;
	int ret;

	/* PLL & startup sequence for 19.2 MHz MCLK -> 178 Mbps 1-lane CSI-2 */
	ret = mt9v115_write16(sensor, MT9V115_REG_PLL_DIV, 0x0325);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_PLL_P_DIV, 0x0b00);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_PLL_CTRL, 0x2047);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_PLL_CTRL, 0x2046);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_STANDBY_CTRL, 0x4505);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_STANDBY_CTRL, 0x4504);
	if (ret)
		return ret;

	msleep(100);
	ret = mt9v115_poll_normal_op(sensor);
	if (ret)
		return ret;

	ret = mt9v115_write16(sensor, MT9V115_REG_COMMAND_RW, 0xfff3);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_TX_CONTROL, 0x5004);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_RESET_MISC, 0x0520);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_RESET_MISC, 0x0564);
	if (ret)
		return ret;
	msleep(50);

	/* Operational PLL divider and MIPI CSI-2 timing */
	ret = mt9v115_write16(sensor, MT9V115_REG_PLL_P_DIV, 0x0200);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_MIPI_CLK_POST_PRE, 0x0d02);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_MIPI_HS_EXIT_TRAIL, 0x0b01);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_MIPI_CLK_TRAIL_ZERO, 0x021d);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_MIPI_CONTROL, 0x783c);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_TX_CONTROL, 0x5004);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_TXFIFO_TRIG_MARK, 0x00a0);
	if (ret)
		return ret;
	ret = mt9v115_modify16(sensor, MT9V115_REG_COMMAND_RW, BIT(0), BIT(0));
	if (ret)
		return ret;

	/* Frame timing & flicker detection */
	ret = mt9v115_write16(sensor, MT9V115_REG_FRAME_LENGTH_LINES, 0x01fd);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_LINE_LENGTH_PCK, 0x02d6);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_REG_FINE_CORRECTION, 0x0012);
	if (ret)
		return ret;
	ret = mt9v115_write8(sensor, MT9V115_VAR_STAT_FD_HEIGHT, 0x07);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_FD_PERIOD_50HZ, 0x0099);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_FD_PERIOD_60HZ, 0x007f);
	if (ret)
		return ret;
	ret = mt9v115_write8(sensor, MT9V115_VAR_FD_SEARCH_F1_50, 0x11);
	if (ret)
		return ret;
	ret = mt9v115_write8(sensor, MT9V115_VAR_FD_SEARCH_F2_50, 0x13);
	if (ret)
		return ret;
	ret = mt9v115_write8(sensor, MT9V115_VAR_FD_SEARCH_F1_60, 0x14);
	if (ret)
		return ret;
	ret = mt9v115_write8(sensor, MT9V115_VAR_FD_SEARCH_F2_60, 0x16);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_FD_MAX_ZONE_50, 0x000d);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_FD_MAX_ZONE_60, 0x0010);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_AE_TARGET_FDZONE, 0x000d);
	if (ret)
		return ret;

	ret = mt9v115_read16(sensor, MT9V115_REG_RESET_MISC, &reg);
	if (ret)
		return ret;
	sensor->is_aac = !!(reg & MT9V115_RESET_MISC_MOD_AAC);

	/* Ensure logical addressing mode for MCU variables (0x8400/0xA000) */
	ret = mt9v115_write16(sensor, MT9V115_REG_LOGICAL_ADDR, 0x0000);
	if (ret)
		return ret;

	/* Enter clean standby then exit standby so MCU runs and services 0x8400 */
	ret = mt9v115_write16(sensor, MT9V115_REG_STANDBY_CTRL, 0x0003);
	if (ret)
		return ret;
	msleep(20);
	ret = mt9v115_write16(sensor, MT9V115_REG_STANDBY_CTRL, 0x0002);
	if (ret)
		return ret;
	msleep(50);

	return 0;
}

static int mt9v115_start_streaming(struct mt9v115 *sensor)
{
	const struct mt9v115_mode *mode = sensor->cur_mode;
	int ret;

	if (!sensor->powered) {
		ret = mt9v115_init_sensor(sensor);
		if (ret)
			return ret;
	}

	/* Configure variable 7.5-30 fps and output size */
	ret = mt9v115_write8(sensor, MT9V115_VAR_SEQ_CMD, 0x01);
	if (ret)
		return ret;
	ret = mt9v115_wait_seq_cmd(sensor);
	if (ret)
		return ret;

	ret = mt9v115_write16(sensor, MT9V115_REG_FRAME_LENGTH_LINES, 0x01fd);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_FD_MAX_ZONE_50, 0x000d);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_FD_MAX_ZONE_60, 0x0010);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_AE_TARGET_FDZONE, 0x0008);
	if (ret)
		return ret;
	ret = mt9v115_write8(sensor, MT9V115_VAR_FD_TRIGGER, 0x0e);
	if (ret)
		return ret;

	ret = mt9v115_write16(sensor, MT9V115_VAR_CAM_WIDTH, mode->width);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_CAM_HEIGHT, mode->height);
	if (ret)
		return ret;
	ret = mt9v115_write16(sensor, MT9V115_VAR_CAM_FOV_WIDTH, mode->fov_width);
	if (ret)
		return ret;

	/* Disable parallel, enable 1-lane MIPI CSI-2, start streaming */
	ret = mt9v115_modify16(sensor, MT9V115_REG_RESET_MISC,
			       MT9V115_RESET_MISC_PAR_EN |
			       MT9V115_RESET_MISC_MIPI_EN,
			       MT9V115_RESET_MISC_MIPI_EN);
	if (ret)
		return ret;
	msleep(20);

	/*
	 * Configure pixel output format BEFORE starting the sequencer:
	 * - UYVY8_2X8:   0x332e=0x0000, 0x3330=0x0000 (IFP YUV422, CSI-2 DT 0x1E)
	 * - SGRBG10_1X10: 0x332e=0x0000, 0x3330=0x0200 (unprocessed 10-bit 8+2
	 *                 raw Bayer bypass from sensor core, CSI-2 DT 0x1E)
	 * - SGRBG8_1X8:  0x332e=0x0040, 0x3330=0x0000 (8-bit Bayer; MCU sets
	 *                 CSI-2 DT 0x2A and word count = width automatically)
	 */
	if (sensor->mbus_code == MEDIA_BUS_FMT_SGRBG10_1X10) {
		ret = mt9v115_write16(sensor, MT9V115_REG_OUTPUT_FMT_CFG, 0x0000);
		if (ret)
			return ret;
		ret = mt9v115_write16(sensor, MT9V115_REG_OUTPUT_FMT_CTRL2, 0x0200);
		if (ret)
			return ret;
	} else if (sensor->mbus_code == MEDIA_BUS_FMT_SGRBG8_1X8) {
		ret = mt9v115_write16(sensor, MT9V115_REG_OUTPUT_FMT_CFG, 0x0040);
		if (ret)
			return ret;
		ret = mt9v115_write16(sensor, MT9V115_REG_OUTPUT_FMT_CTRL2, 0x0000);
		if (ret)
			return ret;
	} else {
		ret = mt9v115_write16(sensor, MT9V115_REG_OUTPUT_FMT_CFG, 0x0000);
		if (ret)
			return ret;
		ret = mt9v115_write16(sensor, MT9V115_REG_OUTPUT_FMT_CTRL2, 0x0000);
		if (ret)
			return ret;
	}

	ret = mt9v115_write8(sensor, MT9V115_VAR_SEQ_CMD, 0x02);
	if (ret)
		return ret;

	return mt9v115_wait_seq_cmd(sensor);
}

static int mt9v115_stop_streaming(struct mt9v115 *sensor)
{
	int ret;

	ret = mt9v115_write8(sensor, MT9V115_VAR_SEQ_CMD, 0x01);
	if (ret)
		return ret;

	return mt9v115_wait_seq_cmd(sensor);
}

static int mt9v115_s_power(struct v4l2_subdev *sd, int on)
{
	struct mt9v115 *sensor = to_mt9v115(sd);
	struct device *dev = &sensor->client->dev;
	int ret = 0;

	mutex_lock(&sensor->lock);

	if (sensor->powered == !!on)
		goto out;

	if (on) {
		ret = pm_runtime_resume_and_get(dev);
		if (ret < 0)
			goto out;
		ret = mt9v115_init_sensor(sensor);
		if (ret) {
			pm_runtime_put(dev);
			goto out;
		}
		sensor->powered = true;
	} else {
		sensor->powered = false;
		pm_runtime_put(dev);
	}

out:
	mutex_unlock(&sensor->lock);
	return ret;
}

static int mt9v115_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct mt9v115 *sensor = to_mt9v115(sd);
	struct device *dev = &sensor->client->dev;
	int ret = 0;

	mutex_lock(&sensor->lock);

	if (sensor->streaming == !!enable)
		goto out;

	if (enable) {
		if (!sensor->powered) {
			ret = pm_runtime_resume_and_get(dev);
			if (ret < 0)
				goto out;
		}
		ret = mt9v115_start_streaming(sensor);
		if (ret) {
			if (!sensor->powered)
				pm_runtime_put(dev);
			goto out;
		}
		sensor->streaming = true;
	} else {
		ret = mt9v115_stop_streaming(sensor);
		sensor->streaming = false;
		if (!sensor->powered)
			pm_runtime_put(dev);
	}

out:
	mutex_unlock(&sensor->lock);
	return ret;
}

static u32 mt9v115_find_mbus_code(u32 code)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mt9v115_mbus_codes); i++) {
		if (mt9v115_mbus_codes[i] == code)
			return code;
	}
	return mt9v115_mbus_codes[0];
}

static int mt9v115_enum_mbus_code(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index >= ARRAY_SIZE(mt9v115_mbus_codes))
		return -EINVAL;

	code->code = mt9v115_mbus_codes[code->index];
	return 0;
}

static int mt9v115_enum_frame_size(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *sd_state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	unsigned int nmodes = (fse->code == MEDIA_BUS_FMT_SGRBG10_1X10) ?
			      1 : ARRAY_SIZE(mt9v115_modes);

	if (fse->index >= nmodes)
		return -EINVAL;
	if (mt9v115_find_mbus_code(fse->code) != fse->code)
		return -EINVAL;

	fse->min_width = mt9v115_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = mt9v115_modes[fse->index].height;
	fse->max_height = fse->min_height;
	return 0;
}

static void mt9v115_fill_format(const struct mt9v115_mode *mode, u32 code,
				struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->code = mt9v115_find_mbus_code(code);
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = (fmt->code == MEDIA_BUS_FMT_UYVY8_2X8) ?
			  V4L2_COLORSPACE_SRGB : V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_DEFAULT;
	fmt->xfer_func = V4L2_XFER_FUNC_DEFAULT;
}

static int mt9v115_init_state(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *sd_state)
{
	struct v4l2_mbus_framefmt *fmt =
		v4l2_subdev_state_get_format(sd_state, 0);

	mt9v115_fill_format(&mt9v115_modes[0], MEDIA_BUS_FMT_UYVY8_2X8, fmt);
	return 0;
}

static int mt9v115_set_fmt(struct v4l2_subdev *sd,
			   struct v4l2_subdev_state *sd_state,
			   struct v4l2_subdev_format *format)
{
	struct mt9v115 *sensor = to_mt9v115(sd);
	const struct mt9v115_mode *mode;
	struct v4l2_mbus_framefmt *fmt;
	u32 code = mt9v115_find_mbus_code(format->format.code);

	if (code == MEDIA_BUS_FMT_SGRBG10_1X10)
		mode = &mt9v115_modes[0];
	else
		mode = v4l2_find_nearest_size(mt9v115_modes,
					      ARRAY_SIZE(mt9v115_modes),
					      width, height,
					      format->format.width,
					      format->format.height);
	mt9v115_fill_format(mode, code, &format->format);

	fmt = v4l2_subdev_state_get_format(sd_state, format->pad);
	*fmt = format->format;

	if (format->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		sensor->cur_mode = mode;
		sensor->mbus_code = format->format.code;
	}

	return 0;
}

static const struct v4l2_subdev_core_ops mt9v115_core_ops = {
	.s_power = mt9v115_s_power,
};

static const struct v4l2_subdev_video_ops mt9v115_video_ops = {
	.s_stream = mt9v115_s_stream,
};

static const struct v4l2_subdev_pad_ops mt9v115_pad_ops = {
	.enum_mbus_code = mt9v115_enum_mbus_code,
	.enum_frame_size = mt9v115_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = mt9v115_set_fmt,
};

static const struct v4l2_subdev_ops mt9v115_subdev_ops = {
	.core = &mt9v115_core_ops,
	.video = &mt9v115_video_ops,
	.pad = &mt9v115_pad_ops,
};

static const struct v4l2_subdev_internal_ops mt9v115_internal_ops = {
	.init_state = mt9v115_init_state,
};

static int __maybe_unused mt9v115_runtime_resume(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct mt9v115 *sensor = to_mt9v115(sd);

	return mt9v115_power_on(sensor);
}

static int __maybe_unused mt9v115_runtime_suspend(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct mt9v115 *sensor = to_mt9v115(sd);

	mt9v115_power_off(sensor);
	return 0;
}

static const struct dev_pm_ops mt9v115_pm_ops = {
	SET_RUNTIME_PM_OPS(mt9v115_runtime_suspend, mt9v115_runtime_resume, NULL)
};

/*
 * Sysfs attribute for standalone bringup testing (start/stop VGA CSI-2 stream
 * without a bridge driver attached yet).
 */
static ssize_t stream_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct mt9v115 *sensor = to_mt9v115(sd);

	return sysfs_emit(buf, "%u\n", sensor->streaming);
}

static ssize_t stream_store(struct device *dev,
			    struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	bool en;
	int ret;

	ret = kstrtobool(buf, &en);
	if (ret)
		return ret;

	ret = mt9v115_s_stream(sd, en);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(stream);

static int mt9v115_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct mt9v115 *sensor;
	u16 chip_id = 0, misc = 0;
	int ret;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->client = client;
	sensor->cur_mode = &mt9v115_modes[0];
	sensor->mbus_code = MEDIA_BUS_FMT_UYVY8_2X8;
	mutex_init(&sensor->lock);

	sensor->xclk = devm_clk_get_optional(dev, "xclk");
	if (IS_ERR(sensor->xclk))
		return dev_err_probe(dev, PTR_ERR(sensor->xclk),
				     "failed to get xclk\n");

	sensor->vddcsi = devm_regulator_get_optional(dev, "vddcsi");
	if (IS_ERR(sensor->vddcsi)) {
		if (PTR_ERR(sensor->vddcsi) == -ENODEV)
			sensor->vddcsi = NULL;
		else
			return dev_err_probe(dev, PTR_ERR(sensor->vddcsi),
					     "failed to get vddcsi\n");
	}

	sensor->vcam = devm_regulator_get_optional(dev, "vcam");
	if (IS_ERR(sensor->vcam)) {
		if (PTR_ERR(sensor->vcam) == -ENODEV)
			sensor->vcam = NULL;
		else
			return dev_err_probe(dev, PTR_ERR(sensor->vcam),
					     "failed to get vcam\n");
	}

	sensor->power_gpios = devm_gpiod_get_array_optional(dev, "power",
							    GPIOD_OUT_LOW);
	if (IS_ERR(sensor->power_gpios))
		return dev_err_probe(dev, PTR_ERR(sensor->power_gpios),
				     "failed to get power gpios\n");

	sensor->standby_gpio = devm_gpiod_get_optional(dev, "standby",
						       GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->standby_gpio))
		return dev_err_probe(dev, PTR_ERR(sensor->standby_gpio),
				     "failed to get standby gpio\n");

	ret = mt9v115_power_on(sensor);
	if (ret)
		return ret;

	ret = mt9v115_read16(sensor, MT9V115_REG_CHIP_ID, &chip_id);
	if (ret) {
		dev_err(dev, "failed to read chip ID: %d\n", ret);
		goto err_power;
	}
	if (chip_id != MT9V115_CHIP_ID) {
		dev_err(dev, "unexpected chip ID 0x%04x (expected 0x%04x)\n",
			chip_id, MT9V115_CHIP_ID);
		ret = -ENODEV;
		goto err_power;
	}

	mt9v115_read16(sensor, MT9V115_REG_RESET_MISC, &misc);
	sensor->is_aac = !!(misc & MT9V115_RESET_MISC_MOD_AAC);

	dev_info(dev, "detected Aptina MT9V115 (id=0x%04x, module=%s, xclk=%lu Hz)\n",
		 chip_id, sensor->is_aac ? "AAC" : "SEMCO",
		 sensor->xclk ? clk_get_rate(sensor->xclk) : 0);

	v4l2_i2c_subdev_init(&sensor->sd, client, &mt9v115_subdev_ops);
	sensor->sd.internal_ops = &mt9v115_internal_ops;
	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto err_power;

	sensor->sd.state_lock = &sensor->lock;
	ret = v4l2_subdev_init_finalize(&sensor->sd);
	if (ret)
		goto err_entity;

	ret = v4l2_async_register_subdev(&sensor->sd);
	if (ret)
		goto err_subdev;

	device_create_file(dev, &dev_attr_stream);

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	return 0;

err_subdev:
	v4l2_subdev_cleanup(&sensor->sd);
err_entity:
	media_entity_cleanup(&sensor->sd.entity);
err_power:
	mt9v115_power_off(sensor);
	return ret;
}

static void mt9v115_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct mt9v115 *sensor = to_mt9v115(sd);

	device_remove_file(&client->dev, &dev_attr_stream);
	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		mt9v115_power_off(sensor);
	pm_runtime_set_suspended(&client->dev);
	mutex_destroy(&sensor->lock);
}

static const struct of_device_id mt9v115_of_match[] = {
	{ .compatible = "aptina,mt9v115" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt9v115_of_match);

static struct i2c_driver mt9v115_driver = {
	.driver = {
		.name = "mt9v115",
		.of_match_table = mt9v115_of_match,
		.pm = &mt9v115_pm_ops,
	},
	.probe = mt9v115_probe,
	.remove = mt9v115_remove,
};
module_i2c_driver(mt9v115_driver);

MODULE_DESCRIPTION("Aptina MT9V115 VGA YUV422 MIPI CSI-2 camera sensor driver");
MODULE_LICENSE("GPL");
