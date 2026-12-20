// SPDX-License-Identifier: GPL-2.0-only
/*
 * Elan Microelectronics EPL259x ambient light and proximity sensor
 *
 * The EPL259x is a combined ALS/PS chip found on several MediaTek
 * MT6739/MT676x boards.  It is a two-address device: the register
 * interface lives at I2C address 0x49 (the stock driver also creates a
 * dummy client at 0x48).  Chip ID register 0x21 reads 0x81 on the
 * EPL259x used here and register 0x20 holds the low revision byte.
 *
 * This driver exposes the two raw measurement channels.  Interrupt and
 * sensor-hub support are intentionally left out; the chip is kept in
 * continuous ALS+PS mode and the values are read on demand.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/string.h>

#include <linux/iio/iio.h>

#define EPL259X_DRV_NAME	"epl259x"

#define EPL259X_REG_ENABLE	0x00
#define EPL259X_REG_ALS_CFG	0x01
#define EPL259X_REG_ALS_FILT	0x02
#define EPL259X_REG_PS_CFG	0x03
#define EPL259X_REG_PS_FILT	0x04
#define EPL259X_REG_LED_CFG	0x05
#define EPL259X_REG_PS_INT	0x06
#define EPL259X_REG_ALS_INT	0x07
#define EPL259X_REG_ALS_ILTL	0x08
#define EPL259X_REG_ALS_ILTH	0x09
#define EPL259X_REG_ALS_IHTL	0x0a
#define EPL259X_REG_ALS_IHTH	0x0b
#define EPL259X_REG_PS_ILTL	0x0c
#define EPL259X_REG_PS_ILTH	0x0d
#define EPL259X_REG_PS_IHTL	0x0e
#define EPL259X_REG_PS_IHTH	0x0f
#define EPL259X_REG_CONTROL	0x10
#define EPL259X_REG_RESET	0x11
#define EPL259X_REG_ALS_STATUS	0x12
#define EPL259X_REG_PS_STATUS	0x1b
#define EPL259X_REG_REV_ID	0x20
#define EPL259X_REG_CHIP_ID	0x21
#define EPL259X_REG_PS_OFSL	0x22
#define EPL259X_REG_PS_OFSH	0x23
#define EPL259X_REG_MISC	0xfc
#define EPL259X_REG_REFRESH	0xfd

/* Register 0x11: bit 0 powers the chip down, bit 1 releases reset. */
#define EPL259X_POWER_ON	0x00
#define EPL259X_POWER_OFF	0x01
#define EPL259X_RESETN_RUN	0x02

/* Register 0x00 low bits select the measurement mode. */
#define EPL259X_MODE_ALS_PS	0x03

#define EPL259X_CHIP_ID_EPL259X	0x81

#define EPL259X_REV_EPL259X	0x8188
#define EPL259X_REV_EPL2590	0x0288

/* Vendor defaults: ALS integration 1024, gain low, 16 cycles. */
#define EPL259X_ALS_CFG_VAL	0x2b
#define EPL259X_ALS_FILT_VAL	0x04
/* PS integration 272, gain low, 16 cycles, IR on, 100 mA. */
#define EPL259X_PS_CFG_VAL	0x23
#define EPL259X_PS_FILT_VAL	0x04
#define EPL259X_LED_CFG_VAL	0x21
#define EPL259X_PS_INT_VAL	0x00
#define EPL259X_ALS_INT_VAL	0x10

/* Default proximity thresholds from the vendor calibration. */
#define EPL259X_PS_THRESHOLD_LOW	1500
#define EPL259X_PS_THRESHOLD_HIGH	1700

/* lux = raw * 300 / 1000, as used by the vendor sensor HAL. */
#define EPL259X_LUX_PER_COUNT_MICRO	300000

struct epl259x_data {
	struct i2c_client *client;
	struct mutex lock;
	u16 revision;
};

static int epl259x_write(struct epl259x_data *data, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = data->client->addr,
		.flags = 0,
		.len = sizeof(buf),
		.buf = buf,
	};
	int ret;

	ret = i2c_transfer(data->client->adapter, &msg, 1);
	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EIO;
}

static int epl259x_write_block(struct epl259x_data *data, u8 reg,
			       const u8 *vals, int len)
{
	u8 buf[8];
	struct i2c_msg msg;
	int ret;

	if (len > (int)sizeof(buf) - 1)
		return -EINVAL;

	buf[0] = reg;
	memcpy(buf + 1, vals, len);

	msg.addr = data->client->addr;
	msg.flags = 0;
	msg.len = len + 1;
	msg.buf = buf;

	ret = i2c_transfer(data->client->adapter, &msg, 1);
	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EIO;
}

static int epl259x_read_block(struct epl259x_data *data, u8 reg,
			      u8 *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = data->client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		}, {
			.addr = data->client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(data->client->adapter, msgs, 2);
	if (ret < 0)
		return ret;
	return ret == 2 ? 0 : -EIO;
}

static int epl259x_read_chip_id(struct epl259x_data *data)
{
	u8 buf[2];
	int ret;

	ret = epl259x_read_block(data, EPL259X_REG_REV_ID, buf, sizeof(buf));
	if (ret)
		return ret;

	data->revision = buf[0] | (buf[1] << 8);

	if (buf[1] != EPL259X_CHIP_ID_EPL259X)
		return -ENODEV;

	return 0;
}

static int epl259x_init(struct epl259x_data *data)
{
	static const u8 als_threshold[4] = { 0, 0, 0, 0 };
	const u8 ps_threshold[4] = {
		EPL259X_PS_THRESHOLD_LOW & 0xff,
		EPL259X_PS_THRESHOLD_LOW >> 8,
		EPL259X_PS_THRESHOLD_HIGH & 0xff,
		EPL259X_PS_THRESHOLD_HIGH >> 8,
	};
	const u8 config[7] = {
		EPL259X_ALS_CFG_VAL,
		EPL259X_ALS_FILT_VAL,
		EPL259X_PS_CFG_VAL,
		EPL259X_PS_FILT_VAL,
		EPL259X_LED_CFG_VAL,
		EPL259X_PS_INT_VAL,
		EPL259X_ALS_INT_VAL,
	};
	u8 misc = 0x77;		/* A/D, normal, gfin, vos, doc */
	int ret;

	mutex_lock(&data->lock);

	/* Put the chip back into a known state. */
	ret = epl259x_write(data, EPL259X_REG_RESET,
			    EPL259X_POWER_ON | EPL259X_RESETN_RUN);
	if (ret)
		goto out;
	ret = epl259x_write(data, EPL259X_REG_PS_STATUS, 0x02);
	if (ret)
		goto out;
	ret = epl259x_write(data, EPL259X_REG_ALS_STATUS, 0x02);
	if (ret)
		goto out;
	ret = epl259x_write(data, EPL259X_REG_RESET,
			    EPL259X_POWER_OFF);
	if (ret)
		goto out;

	/* Re-load the chip's analogue front end. */
	ret = epl259x_write(data, EPL259X_REG_REFRESH, 0x8e);
	if (ret)
		goto out;
	if (data->revision == EPL259X_REV_EPL2590) {
		ret = epl259x_write(data, 0xfb, 0x21);
		if (ret)
			goto out;
		ret = epl259x_write(data, 0xfb, 0x20);
		if (ret)
			goto out;
		misc = 0xb7;
	} else {
		ret = epl259x_write(data, 0xfe, 0x22);
		if (ret)
			goto out;
		ret = epl259x_write(data, 0xfe, 0x02);
		if (ret)
			goto out;
	}
	ret = epl259x_write(data, EPL259X_REG_REFRESH, 0x00);
	if (ret)
		goto out;
	ret = epl259x_write(data, EPL259X_REG_MISC, misc);
	if (ret)
		goto out;

	ret = epl259x_write_block(data, EPL259X_REG_ALS_ILTL,
				  als_threshold, sizeof(als_threshold));
	if (ret)
		goto out;
	ret = epl259x_write_block(data, EPL259X_REG_PS_ILTL,
				  ps_threshold, sizeof(ps_threshold));
	if (ret)
		goto out;

	ret = epl259x_write(data, EPL259X_REG_ALS_STATUS, 0x02);
	if (ret)
		goto out;
	ret = epl259x_write(data, EPL259X_REG_PS_STATUS, 0x02);
	if (ret)
		goto out;
	ret = epl259x_write(data, EPL259X_REG_PS_OFSL, 0x00);
	if (ret)
		goto out;
	ret = epl259x_write(data, EPL259X_REG_PS_OFSH, 0x00);
	if (ret)
		goto out;

	ret = epl259x_write_block(data, EPL259X_REG_ALS_CFG,
				  config, sizeof(config));
	if (ret)
		goto out;

	/* Leave the chip powered off at idle; epl259x_read_raw() wakes on demand. */
	ret = epl259x_write(data, EPL259X_REG_ENABLE, EPL259X_MODE_ALS_PS);
	if (ret)
		goto out;
	ret = epl259x_write(data, EPL259X_REG_RESET, EPL259X_POWER_OFF);
	if (ret)
		goto out;

	mutex_unlock(&data->lock);
	return 0;

out:
	mutex_unlock(&data->lock);
	return ret;
}

static int epl259x_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct epl259x_data *data = iio_priv(indio_dev);
	u8 buf[5];
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		mutex_lock(&data->lock);
		ret = epl259x_write(data, EPL259X_REG_RESET,
				    EPL259X_POWER_ON | EPL259X_RESETN_RUN);
		if (!ret) {
			/* ALS/PS sensing takes roughly 33 ms at defaults. */
			msleep(50);
			if (chan->type == IIO_LIGHT)
				ret = epl259x_read_block(data,
							 EPL259X_REG_ALS_STATUS,
							 buf, sizeof(buf));
			else
				ret = epl259x_read_block(data,
							 EPL259X_REG_PS_STATUS,
							 buf, sizeof(buf));
		}
		epl259x_write(data, EPL259X_REG_RESET, EPL259X_POWER_OFF);
		mutex_unlock(&data->lock);
		if (ret)
			return ret;

		/* Channels are little-endian pairs after the status byte. */
		*val = buf[3] | (buf[4] << 8);
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		if (chan->type != IIO_LIGHT)
			return -EINVAL;
		*val = 0;
		*val2 = EPL259X_LUX_PER_COUNT_MICRO;
		return IIO_VAL_INT_PLUS_MICRO;

	default:
		return -EINVAL;
	}
}

static const struct iio_info epl259x_info = {
	.read_raw = epl259x_read_raw,
};

static const struct iio_chan_spec epl259x_channels[] = {
	{
		.type = IIO_LIGHT,
		.channel = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				      BIT(IIO_CHAN_INFO_SCALE),
	},
	{
		.type = IIO_PROXIMITY,
		.channel = 1,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

static int epl259x_probe(struct i2c_client *client)
{
	struct iio_dev *indio_dev;
	struct epl259x_data *data;
	int ret;

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;
	mutex_init(&data->lock);
	i2c_set_clientdata(client, indio_dev);

	ret = epl259x_read_chip_id(data);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "not an EPL259x (chip id read failed)\n");

	ret = epl259x_init(data);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "failed to initialise the sensor\n");

	indio_dev->name = EPL259X_DRV_NAME;
	indio_dev->info = &epl259x_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = epl259x_channels;
	indio_dev->num_channels = ARRAY_SIZE(epl259x_channels);

	ret = devm_iio_device_register(&client->dev, indio_dev);
	if (ret)
		return ret;

	dev_info(&client->dev, "EPL259x ALS/PS, revision 0x%04x\n",
		 data->revision);
	return 0;
}

static void epl259x_remove(struct i2c_client *client)
{
	struct iio_dev *indio_dev = i2c_get_clientdata(client);
	struct epl259x_data *data = iio_priv(indio_dev);

	mutex_lock(&data->lock);
	epl259x_write(data, EPL259X_REG_RESET, EPL259X_POWER_OFF);
	mutex_unlock(&data->lock);
}

static int epl259x_suspend(struct device *dev)
{
	struct iio_dev *indio_dev = dev_get_drvdata(dev);
	struct epl259x_data *data = iio_priv(indio_dev);
	int ret;

	mutex_lock(&data->lock);
	ret = epl259x_write(data, EPL259X_REG_RESET, EPL259X_POWER_OFF);
	mutex_unlock(&data->lock);
	return ret;
}

static int epl259x_resume(struct device *dev)
{
	struct iio_dev *indio_dev = dev_get_drvdata(dev);
	struct epl259x_data *data = iio_priv(indio_dev);

	return epl259x_init(data);
}

static DEFINE_SIMPLE_DEV_PM_OPS(epl259x_pm_ops, epl259x_suspend, epl259x_resume);

static const struct i2c_device_id epl259x_id[] = {
	{ "epl259x", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, epl259x_id);

static const struct of_device_id epl259x_of_match[] = {
	{ .compatible = "elan,epl259x" },
	{ }
};
MODULE_DEVICE_TABLE(of, epl259x_of_match);

static struct i2c_driver epl259x_driver = {
	.driver = {
		.name = EPL259X_DRV_NAME,
		.of_match_table = epl259x_of_match,
		.pm = pm_sleep_ptr(&epl259x_pm_ops),
	},
	.probe = epl259x_probe,
	.remove = epl259x_remove,
	.id_table = epl259x_id,
};
module_i2c_driver(epl259x_driver);

MODULE_AUTHOR("K-Touch i9 mainline bring-up");
MODULE_DESCRIPTION("Elan EPL259x ALS and proximity sensor driver");
MODULE_LICENSE("GPL");
