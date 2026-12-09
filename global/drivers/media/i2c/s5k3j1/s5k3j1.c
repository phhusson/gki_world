// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S5K3J1 front camera sensor (10 MP, 4-lane MIPI CSI-2).
 *
 * This is the mainline-shaped V4L2 subdev for the S10e front camera: it
 * powers the sensor, checks the chip ID, loads the vendor Global and
 * 3648x2736@30 setfiles, and exposes the default RAW10 mode as a source pad.
 * The CSIS receiver side is brought up separately.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>
#include <media/v4l2-subdev.h>

#include "s5k3j1-setA.h"

#define S5K3J1_REG_CHIP_ID	0x0002
#define S5K3J1_CHIP_ID		0xa101

#define S5K3J1_DEFAULT_WIDTH	3648
#define S5K3J1_DEFAULT_HEIGHT	2736
#define S5K3J1_DEFAULT_MBUS	MEDIA_BUS_FMT_SGRBG10_1X10
#define S5K3J1_MCLK_FREQ	26000000

static const char * const s5k3j1_supply_names[] = {
	"vddaf",	/* VDDAF 2.8 V */
	"vdda",		/* VDDA 2.95 V */
	"vddio",	/* VDDIO 1.8 V */
	"vddd",		/* VDDD 1.05 V */
};
#define S5K3J1_NUM_SUPPLIES	ARRAY_SIZE(s5k3j1_supply_names)

struct s5k3j1 {
	struct device *dev;
	struct i2c_client *client;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct mutex lock;		/* power sequencing */
	struct mutex state_lock;	/* V4L2 subdev state */
	struct clk *mclk;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[S5K3J1_NUM_SUPPLIES];
	bool powered;
	bool tables_loaded;
	bool streaming;
	u16 chip_id;
};

#define to_s5k3j1(_sd)	container_of(_sd, struct s5k3j1, sd)

static int s5k3j1_read(struct s5k3j1 *sensor, u16 reg, u8 *buf, int len)
{
	u8 addr[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{
			.addr = sensor->client->addr,
			.flags = 0,
			.len = sizeof(addr),
			.buf = addr,
		}, {
			.addr = sensor->client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(sensor->client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	return ret == ARRAY_SIZE(msgs) ? 0 : -EIO;
}

static int s5k3j1_write8(struct s5k3j1 *sensor, u16 reg, u8 val)
{
	u8 buf[3] = { reg >> 8, reg & 0xff, val };
	struct i2c_msg msg = {
		.addr = sensor->client->addr,
		.flags = 0,
		.len = sizeof(buf),
		.buf = buf,
	};
	int ret;

	ret = i2c_transfer(sensor->client->adapter, &msg, 1);
	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EIO;
}

static int s5k3j1_write16(struct s5k3j1 *sensor, u16 reg, u16 val)
{
	u8 buf[4] = { reg >> 8, reg & 0xff, val >> 8, val & 0xff };
	struct i2c_msg msg = {
		.addr = sensor->client->addr,
		.flags = 0,
		.len = sizeof(buf),
		.buf = buf,
	};
	int ret;

	ret = i2c_transfer(sensor->client->adapter, &msg, 1);
	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EIO;
}

static int s5k3j1_write_burst(struct s5k3j1 *sensor, u16 reg,
			      const u32 *records, int count)
{
	int len = 2 + count * 2;
	struct i2c_msg msg;
	u8 *buf;
	int i, ret;

	buf = kmalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf[0] = reg >> 8;
	buf[1] = reg & 0xff;
	for (i = 0; i < count; i++) {
		u16 val = records[i * 3 + 1] & 0xffff;

		buf[2 + i * 2] = val >> 8;
		buf[3 + i * 2] = val & 0xff;
	}

	msg.addr = sensor->client->addr;
	msg.flags = 0;
	msg.len = len;
	msg.buf = buf;
	ret = i2c_transfer(sensor->client->adapter, &msg, 1);
	kfree(buf);
	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EIO;
}

static int s5k3j1_write_table(struct s5k3j1 *sensor, const u32 *regs,
			      u32 size)
{
	u32 i = 0;
	int ret = 0;

	while (i + 2 < size) {
		u32 addr = regs[i];
		u32 data = regs[i + 1];
		u32 byte = regs[i + 2];

		if (addr == I2C_MODE_BURST_ADDR) {
			int count = 0;

			while (i + 3 + count * 3 + 2 < size &&
			       regs[i + 3 + count * 3] == I2C_MODE_BURST_DATA)
				count++;
			if (!count) {
				i += 3;
				continue;
			}

			ret = s5k3j1_write_burst(sensor, data & 0xffff,
						 &regs[i + 3], count);
			if (ret) {
				dev_err(sensor->dev,
					"burst 0x%04x count %d failed: %d\n",
					data & 0xffff, count, ret);
				return ret;
			}
			i += 3 + count * 3;
			continue;
		}

		if (addr == I2C_MODE_DELAY) {
			if (data)
				usleep_range(data, data);
			i += 3;
			continue;
		}

		if (byte == 0x1)
			ret = s5k3j1_write8(sensor, addr, data);
		else if (byte == 0x2)
			ret = s5k3j1_write16(sensor, addr, data);
		if (ret) {
			dev_err(sensor->dev,
				"write fail at %u: addr 0x%04x data 0x%04x byte %u: %d\n",
				i, addr, data, byte, ret);
			return ret;
		}
		i += 3;
	}

	return 0;
}

static int s5k3j1_power_on(struct s5k3j1 *sensor)
{
	int ret;

	if (sensor->powered)
		return 0;

	ret = regulator_bulk_enable(S5K3J1_NUM_SUPPLIES, sensor->supplies);
	if (ret)
		return ret;

	if (sensor->mclk) {
		ret = clk_prepare_enable(sensor->mclk);
		if (ret)
			goto err_regulators;
	}

	gpiod_set_value_cansleep(sensor->reset, 1);
	usleep_range(10000, 15000);
	sensor->powered = true;

	return 0;

err_regulators:
	regulator_bulk_disable(S5K3J1_NUM_SUPPLIES, sensor->supplies);
	return ret;
}

static void s5k3j1_power_off(struct s5k3j1 *sensor)
{
	if (!sensor->powered)
		return;

	if (sensor->streaming) {
		s5k3j1_write8(sensor, 0x0100, 0x00);
		sensor->streaming = false;
	}
	sensor->tables_loaded = false;

	gpiod_set_value_cansleep(sensor->reset, 0);
	if (sensor->mclk)
		clk_disable_unprepare(sensor->mclk);
	regulator_bulk_disable(S5K3J1_NUM_SUPPLIES, sensor->supplies);
	sensor->powered = false;
}

static int s5k3j1_read_id(struct s5k3j1 *sensor)
{
	u8 buf[2];
	int ret;

	ret = s5k3j1_read(sensor, S5K3J1_REG_CHIP_ID, buf, sizeof(buf));
	if (ret)
		return ret;

	sensor->chip_id = (buf[0] << 8) | buf[1];
	if (sensor->chip_id != S5K3J1_CHIP_ID)
		return -ENODEV;

	return 0;
}

static int s5k3j1_start_stream(struct s5k3j1 *sensor)
{
	int ret;

	ret = s5k3j1_power_on(sensor);
	if (ret)
		return ret;

	if (!sensor->tables_loaded) {
		ret = s5k3j1_write_table(sensor,
					 sensor_3j1_setfile_A_Global,
					 ARRAY_SIZE(sensor_3j1_setfile_A_Global));
		if (ret)
			return ret;
		sensor->tables_loaded = true;
		/*
		 * The global table downloads the sensor firmware.  The vendor
		 * does this at camera-open and only changes the mode later, so
		 * let the firmware come up before programming the mode/PLL.
		 */
		msleep(50);
	}

	ret = s5k3j1_write_table(sensor,
				 sensor_3j1_setfile_A_3648x2736_30fps,
				 ARRAY_SIZE(sensor_3j1_setfile_A_3648x2736_30fps));
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	/* Full-resolution crop/output on the 3976x2736 array. */
	ret = s5k3j1_write16(sensor, 0x6028, 0x2000);
	if (!ret)
		ret = s5k3j1_write16(sensor, 0x0344, 164);
	if (!ret)
		ret = s5k3j1_write16(sensor, 0x0346, 0);
	if (!ret)
		ret = s5k3j1_write16(sensor, 0x0348, 3811);
	if (!ret)
		ret = s5k3j1_write16(sensor, 0x034A, 2735);
	if (!ret)
		ret = s5k3j1_write16(sensor, 0x034C, S5K3J1_DEFAULT_WIDTH);
	if (!ret)
		ret = s5k3j1_write16(sensor, 0x034E, S5K3J1_DEFAULT_HEIGHT);
	if (!ret)
		ret = s5k3j1_write16(sensor, 0x0400, 0x0000);
	if (!ret)
		ret = s5k3j1_write16(sensor, 0x0404, 0x0010);
	if (ret)
		return ret;

	/* Release group hold, dual-sync master, then sensor stream on. */
	ret = s5k3j1_write8(sensor, 0x0104, 0x00);
	if (ret)
		return ret;
	msleep(8);
	ret = s5k3j1_write16(sensor, 0x0A70, 0x0001);
	if (!ret)
		ret = s5k3j1_write16(sensor, 0x0A72, 0x0100);
	if (!ret)
		ret = s5k3j1_write8(sensor, 0x0100, 0x01);
	if (!ret)
		ret = s5k3j1_write8(sensor, 0x021E, 0x00);
	if (ret)
		return ret;

	sensor->streaming = true;
	return 0;
}

static void s5k3j1_stop_stream(struct s5k3j1 *sensor)
{
	if (!sensor->streaming)
		return;

	s5k3j1_write8(sensor, 0x0100, 0x00);
	sensor->streaming = false;
}

/* ------------------------------------------------------------------ */
/* V4L2 subdev                                                         */
/* ------------------------------------------------------------------ */

static int s5k3j1_s_power(struct v4l2_subdev *sd, int on)
{
	struct s5k3j1 *sensor = to_s5k3j1(sd);
	int ret = 0;

	mutex_lock(&sensor->lock);
	if (on)
		ret = s5k3j1_power_on(sensor);
	else
		s5k3j1_power_off(sensor);
	mutex_unlock(&sensor->lock);

	return ret;
}

static int s5k3j1_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct s5k3j1 *sensor = to_s5k3j1(sd);
	int ret = 0;

	mutex_lock(&sensor->lock);
	if (enable)
		ret = s5k3j1_start_stream(sensor);
	else
		s5k3j1_stop_stream(sensor);
	mutex_unlock(&sensor->lock);

	return ret;
}

static int s5k3j1_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = S5K3J1_DEFAULT_MBUS;
	return 0;
}

static int s5k3j1_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index > 0 || fse->code != S5K3J1_DEFAULT_MBUS)
		return -EINVAL;

	fse->min_width = S5K3J1_DEFAULT_WIDTH;
	fse->max_width = S5K3J1_DEFAULT_WIDTH;
	fse->min_height = S5K3J1_DEFAULT_HEIGHT;
	fse->max_height = S5K3J1_DEFAULT_HEIGHT;

	return 0;
}

static int s5k3j1_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *format)
{
	struct v4l2_mbus_framefmt *fmt;

	if (format->pad != 0)
		return -EINVAL;

	fmt = v4l2_subdev_state_get_format(state, format->pad);
	if (!fmt)
		return -EINVAL;

	format->format.code = S5K3J1_DEFAULT_MBUS;
	format->format.width = S5K3J1_DEFAULT_WIDTH;
	format->format.height = S5K3J1_DEFAULT_HEIGHT;
	format->format.field = V4L2_FIELD_NONE;
	format->format.colorspace = V4L2_COLORSPACE_RAW;
	*fmt = format->format;

	return 0;
}

static int s5k3j1_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *fmt = v4l2_subdev_state_get_format(state, 0);

	if (!fmt)
		return -EINVAL;

	*fmt = (struct v4l2_mbus_framefmt) {
		.width = S5K3J1_DEFAULT_WIDTH,
		.height = S5K3J1_DEFAULT_HEIGHT,
		.code = S5K3J1_DEFAULT_MBUS,
		.field = V4L2_FIELD_NONE,
		.colorspace = V4L2_COLORSPACE_RAW,
	};

	return 0;
}

static const struct v4l2_subdev_video_ops s5k3j1_video_ops = {
	.s_stream = s5k3j1_s_stream,
};

static const struct v4l2_subdev_core_ops s5k3j1_core_ops = {
	.s_power = s5k3j1_s_power,
};

static const struct v4l2_subdev_pad_ops s5k3j1_pad_ops = {
	.enum_mbus_code = s5k3j1_enum_mbus_code,
	.enum_frame_size = s5k3j1_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = s5k3j1_set_fmt,
};

static const struct v4l2_subdev_ops s5k3j1_subdev_ops = {
	.core = &s5k3j1_core_ops,
	.video = &s5k3j1_video_ops,
	.pad = &s5k3j1_pad_ops,
};

static const struct v4l2_subdev_internal_ops s5k3j1_internal_ops = {
	.init_state = s5k3j1_init_state,
};

static const struct media_entity_operations s5k3j1_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

/* ------------------------------------------------------------------ */
/* Debug sysfs                                                         */
/* ------------------------------------------------------------------ */

static ssize_t chip_id_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k3j1 *sensor = to_s5k3j1(sd);

	return sysfs_emit(buf, "0x%04x\n", sensor->chip_id);
}
static DEVICE_ATTR_RO(chip_id);

static ssize_t power_state_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k3j1 *sensor = to_s5k3j1(sd);

	return sysfs_emit(buf, "%d\n", sensor->powered);
}

static ssize_t power_state_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k3j1 *sensor = to_s5k3j1(sd);
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;

	mutex_lock(&sensor->lock);
	if (on)
		ret = s5k3j1_power_on(sensor);
	else
		s5k3j1_power_off(sensor);
	mutex_unlock(&sensor->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(power_state);

static ssize_t stream_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k3j1 *sensor = to_s5k3j1(sd);

	return sysfs_emit(buf, "%d\n", sensor->streaming);
}

static ssize_t stream_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k3j1 *sensor = to_s5k3j1(sd);
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;

	mutex_lock(&sensor->lock);
	if (on)
		ret = s5k3j1_start_stream(sensor);
	else
		s5k3j1_stop_stream(sensor);
	mutex_unlock(&sensor->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(stream);

static struct attribute *s5k3j1_attrs[] = {
	&dev_attr_chip_id.attr,
	&dev_attr_power_state.attr,
	&dev_attr_stream.attr,
	NULL,
};

static const struct attribute_group s5k3j1_attr_group = {
	.attrs = s5k3j1_attrs,
};

/* ------------------------------------------------------------------ */
/* Probe / remove                                                      */
/* ------------------------------------------------------------------ */

static int s5k3j1_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct s5k3j1 *sensor;
	unsigned long freq;
	int ret, i;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->dev = dev;
	sensor->client = client;
	mutex_init(&sensor->lock);
	mutex_init(&sensor->state_lock);

	v4l2_i2c_subdev_init(&sensor->sd, client, &s5k3j1_subdev_ops);
	sensor->sd.state_lock = &sensor->state_lock;

	sensor->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(sensor->reset))
		return dev_err_probe(dev, PTR_ERR(sensor->reset),
				     "failed to get reset GPIO\n");

	sensor->mclk = devm_clk_get_optional(dev, "mclk");
	if (IS_ERR(sensor->mclk))
		return dev_err_probe(dev, PTR_ERR(sensor->mclk),
				     "failed to get MCLK\n");
	if (sensor->mclk) {
		freq = clk_get_rate(sensor->mclk);
		if (freq != S5K3J1_MCLK_FREQ)
			dev_warn(dev, "MCLK is %lu Hz, expected %u Hz\n",
				 freq, S5K3J1_MCLK_FREQ);
	}

	for (i = 0; i < S5K3J1_NUM_SUPPLIES; i++)
		sensor->supplies[i].supply = s5k3j1_supply_names[i];

	ret = devm_regulator_bulk_get(dev, S5K3J1_NUM_SUPPLIES,
				      sensor->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	ret = s5k3j1_power_on(sensor);
	if (ret)
		return dev_err_probe(dev, ret, "failed to power on\n");

	ret = s5k3j1_read_id(sensor);
	if (ret) {
		dev_err_probe(dev, ret, "S5K3J1 not found (id 0x%04x)\n",
			      sensor->chip_id);
		goto err_power;
	}

	dev_info(dev, "S5K3J1 detected, chip ID 0x%04x\n", sensor->chip_id);

	sensor->sd.internal_ops = &s5k3j1_internal_ops;
	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->sd.entity.ops = &s5k3j1_entity_ops;
	sensor->sd.fwnode = dev_fwnode(dev);

	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto err_power;

	ret = v4l2_subdev_init_finalize(&sensor->sd);
	if (ret)
		goto err_media;

	ret = devm_device_add_group(dev, &s5k3j1_attr_group);
	if (ret)
		goto err_subdev;

	ret = v4l2_async_register_subdev(&sensor->sd);
	if (ret)
		goto err_subdev;

	/* The sensor is powered down until a bridge or the debug knob asks. */
	s5k3j1_power_off(sensor);

	return 0;

err_subdev:
	v4l2_subdev_cleanup(&sensor->sd);
err_media:
	media_entity_cleanup(&sensor->sd.entity);
err_power:
	s5k3j1_power_off(sensor);
	return ret;
}

static void s5k3j1_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct s5k3j1 *sensor = to_s5k3j1(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	s5k3j1_power_off(sensor);
	mutex_destroy(&sensor->state_lock);
	mutex_destroy(&sensor->lock);
}

static const struct of_device_id s5k3j1_of_match[] = {
	{ .compatible = "samsung,s5k3j1" },
	{ }
};
MODULE_DEVICE_TABLE(of, s5k3j1_of_match);

static const struct i2c_device_id s5k3j1_id[] = {
	{ "s5k3j1", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, s5k3j1_id);

static struct i2c_driver s5k3j1_driver = {
	.driver = {
		.name = "s5k3j1",
		.of_match_table = s5k3j1_of_match,
	},
	.probe = s5k3j1_probe,
	.remove = s5k3j1_remove,
	.id_table = s5k3j1_id,
};
module_i2c_driver(s5k3j1_driver);

MODULE_DESCRIPTION("Samsung S5K3J1 front camera sensor");
MODULE_AUTHOR("gki_world");
MODULE_LICENSE("GPL");
