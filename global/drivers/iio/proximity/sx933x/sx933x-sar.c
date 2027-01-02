// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal IIO proximity driver for Semtech SX933x SAR capacitive sensor
 * (16-bit big-endian register addresses, 32-bit big-endian values).
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#define SX933X_REG_IRQSRC	0x4000
#define SX933X_REG_IRQMSK	0x4004
#define SX933X_REG_INFO		0x4288
#define SX933X_REG_STAT0	0x8000
#define SX933X_REG_GNRLCTRL0	0x801c
#define SX933X_REG_GNRLCTRL1	0x8020

struct sx933x_data {
	struct i2c_client *client;
	struct regulator *vdd;
	struct mutex lock;
};

static int sx933x_read32(struct i2c_client *client, u16 reg, u32 *val)
{
	u8 abuf[2] = { reg >> 8, reg & 0xff };
	u8 vbuf[4];
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = sizeof(abuf),
			.buf = abuf,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = sizeof(vbuf),
			.buf = vbuf,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;

	*val = ((u32)vbuf[0] << 24) | ((u32)vbuf[1] << 16) |
	       ((u32)vbuf[2] << 8) | vbuf[3];
	return 0;
}

static int sx933x_write32(struct i2c_client *client, u16 reg, u32 val)
{
	u8 buf[6] = {
		reg >> 8, reg & 0xff,
		(val >> 24) & 0xff, (val >> 16) & 0xff,
		(val >> 8) & 0xff, val & 0xff,
	};
	int ret;

	ret = i2c_master_send(client, buf, sizeof(buf));
	return ret == sizeof(buf) ? 0 : (ret < 0 ? ret : -EIO);
}

static int sx933x_apply_reg_init(struct i2c_client *client);

static int sx933x_read_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan,
			   int *val, int *val2, long mask)
{
	struct sx933x_data *d = iio_priv(indio_dev);
	u32 stat = 0;
	int ret;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	mutex_lock(&d->lock);
	if (d->vdd) {
		ret = regulator_enable(d->vdd);
		if (ret) {
			mutex_unlock(&d->lock);
			return ret;
		}
		usleep_range(5000, 8000);
		sx933x_apply_reg_init(d->client);
	}
	ret = sx933x_read32(d->client, SX933X_REG_STAT0, &stat);
	if (d->vdd)
		regulator_disable(d->vdd);
	mutex_unlock(&d->lock);
	if (ret)
		return ret;

	*val = (stat >> chan->channel) & 1;
	return IIO_VAL_INT;
}

static const struct iio_chan_spec sx933x_channels[] = {
	{ .type = IIO_PROXIMITY, .indexed = 1, .channel = 0, .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) },
	{ .type = IIO_PROXIMITY, .indexed = 1, .channel = 1, .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) },
	{ .type = IIO_PROXIMITY, .indexed = 1, .channel = 2, .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) },
	{ .type = IIO_PROXIMITY, .indexed = 1, .channel = 3, .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) },
	{ .type = IIO_PROXIMITY, .indexed = 1, .channel = 4, .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) },
};

static const struct iio_info sx933x_info = {
	.read_raw = sx933x_read_raw,
};

static int sx933x_apply_reg_init(struct i2c_client *client)
{
	struct device_node *np = client->dev.of_node;
	int count, i, ret;

	count = of_property_count_u32_elems(np, "semtech,reg-init");
	if (count <= 0 || (count & 1))
		return 0;

	for (i = 0; i < count; i += 2) {
		u32 reg = 0, val = 0;

		of_property_read_u32_index(np, "semtech,reg-init", i, &reg);
		of_property_read_u32_index(np, "semtech,reg-init", i + 1, &val);
		ret = sx933x_write32(client, (u16)reg, val);
		if (ret)
			dev_warn(&client->dev, "reg-init 0x%04x=0x%08x failed: %d\n",
				 reg, val, ret);
	}
	return count / 2;
}

static int sx933x_probe(struct i2c_client *client)
{
	struct iio_dev *indio_dev;
	struct sx933x_data *d;
	struct regulator *vdd;
	u32 info = 0, irqsrc = 0;
	int ret, nregs;

	vdd = devm_regulator_get_optional(&client->dev, "vdd");
	if (IS_ERR(vdd)) {
		if (PTR_ERR(vdd) != -ENODEV)
			return dev_err_probe(&client->dev, PTR_ERR(vdd),
					     "failed to get vdd\n");
		vdd = NULL;
	}

	if (vdd) {
		ret = regulator_enable(vdd);
		if (ret)
			return dev_err_probe(&client->dev, ret,
					     "failed to enable vdd\n");
	}

	usleep_range(5000, 8000);

	ret = sx933x_read32(client, SX933X_REG_INFO, &info);
	if (ret) {
		if (vdd)
			regulator_disable(vdd);
		return dev_err_probe(&client->dev, ret, "failed to read INFO\n");
	}

	sx933x_read32(client, SX933X_REG_IRQSRC, &irqsrc);
	nregs = sx933x_apply_reg_init(client);

	/* Keep rail off until userspace reads a channel. */
	if (vdd)
		regulator_disable(vdd);

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*d));
	if (!indio_dev)
		return -ENOMEM;

	d = iio_priv(indio_dev);
	d->client = client;
	d->vdd = vdd;
	mutex_init(&d->lock);

	indio_dev->name = "sx933x";
	indio_dev->info = &sx933x_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = sx933x_channels;
	indio_dev->num_channels = ARRAY_SIZE(sx933x_channels);

	ret = devm_iio_device_register(&client->dev, indio_dev);
	if (ret)
		return ret;

	dev_info(&client->dev, "SX933x SAR ready (info=0x%08x irqsrc=0x%08x init=%d)\n",
		 info, irqsrc, nregs);
	return 0;
}

static const struct of_device_id sx933x_of_match[] = {
	{ .compatible = "semtech,sx933x" },
	{ }
};
MODULE_DEVICE_TABLE(of, sx933x_of_match);

static struct i2c_driver sx933x_driver = {
	.driver = {
		.name = "sx933x-sar",
		.of_match_table = sx933x_of_match,
	},
	.probe = sx933x_probe,
};
module_i2c_driver(sx933x_driver);

MODULE_DESCRIPTION("Minimal IIO proximity driver for Semtech SX933x SAR sensor");
MODULE_LICENSE("GPL");
