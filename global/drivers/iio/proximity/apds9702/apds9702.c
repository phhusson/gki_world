// SPDX-License-Identifier: GPL-2.0-only
/*
 * Avago APDS-9702 IR proximity sensor IIO driver.
 *
 * Register bit layout and default burst/threshold parameters derived from
 * Sony Mobile's apds9702.c / board-rio-grande.c on Sony Xperia U (ST25i).
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>

#define APDS9702_TRIG_SHIFT	15
#define APDS9702_PWR_SHIFT	14
#define APDS9702_NBURST_SHIFT	10
#define APDS9702_FREQ_SHIFT	8
#define APDS9702_DUR_SHIFT	6
#define APDS9702_TH_SHIFT	2
#define APDS9702_RFILT_SHIFT	0

#define APDS9702_SETTLE_MS	30

struct apds9702_data {
	struct i2c_client *client;
	struct gpio_desc *dout_gpio;
	struct mutex lock;
	u16 ctl_reg;
};

static int apds9702_write_ctl(struct i2c_client *client, u16 ctl)
{
	return i2c_smbus_write_byte_data(client, ctl & 0xff, ctl >> 8);
}

static int apds9702_read_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan,
			     int *val, int *val2, long mask)
{
	struct apds9702_data *data = iio_priv(indio_dev);
	int ret, detected;

	if (chan->type != IIO_PROXIMITY || mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	mutex_lock(&data->lock);
	ret = apds9702_write_ctl(data->client, data->ctl_reg);
	if (ret < 0)
		goto out_unlock;

	msleep(APDS9702_SETTLE_MS);
	detected = gpiod_get_value_cansleep(data->dout_gpio);

	/* Power down IR LED emitter after sampling. */
	apds9702_write_ctl(data->client, 0);

	if (detected < 0) {
		ret = detected;
		goto out_unlock;
	}

	*val = detected ? 1 : 0;
	ret = IIO_VAL_INT;

out_unlock:
	mutex_unlock(&data->lock);
	return ret;
}

static const struct iio_chan_spec apds9702_channels[] = {
	{
		.type = IIO_PROXIMITY,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

static const struct iio_info apds9702_info = {
	.read_raw = apds9702_read_raw,
};

static int apds9702_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct apds9702_data *data;
	u32 nburst = 7, freq = 3, dur = 2, th = 15, rfilt = 0;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;
	mutex_init(&data->lock);

	data->dout_gpio = devm_gpiod_get(dev, "dout", GPIOD_IN);
	if (IS_ERR(data->dout_gpio))
		return dev_err_probe(dev, PTR_ERR(data->dout_gpio),
				     "failed to get dout GPIO\n");

	of_property_read_u32(dev->of_node, "avago,nburst", &nburst);
	of_property_read_u32(dev->of_node, "avago,freq", &freq);
	of_property_read_u32(dev->of_node, "avago,duration", &dur);
	of_property_read_u32(dev->of_node, "avago,threshold", &th);
	of_property_read_u32(dev->of_node, "avago,rfilt", &rfilt);

	data->ctl_reg = (1U << APDS9702_TRIG_SHIFT) |
			(1U << APDS9702_PWR_SHIFT) |
			((nburst & 0xf) << APDS9702_NBURST_SHIFT) |
			((freq & 0x3) << APDS9702_FREQ_SHIFT) |
			((dur & 0x3) << APDS9702_DUR_SHIFT) |
			((th & 0xf) << APDS9702_TH_SHIFT) |
			((rfilt & 0x3) << APDS9702_RFILT_SHIFT);

	/* Verify I2C ACK and ensure emitter starts powered off. */
	ret = apds9702_write_ctl(client, 0);
	if (ret < 0)
		return dev_err_probe(dev, ret, "APDS9702 I2C probe write failed\n");

	indio_dev->name = "apds9702";
	indio_dev->info = &apds9702_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = apds9702_channels;
	indio_dev->num_channels = ARRAY_SIZE(apds9702_channels);

	ret = devm_iio_device_register(dev, indio_dev);
	if (ret)
		return ret;

	dev_info(dev, "APDS9702 proximity sensor ready (ctl=0x%04x)\n",
		 data->ctl_reg);
	return 0;
}

static const struct of_device_id apds9702_of_match[] = {
	{ .compatible = "avago,apds9702" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, apds9702_of_match);

static const struct i2c_device_id apds9702_id[] = {
	{ "apds9702" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, apds9702_id);

static struct i2c_driver apds9702_driver = {
	.driver = {
		.name = "apds9702",
		.of_match_table = apds9702_of_match,
	},
	.probe = apds9702_probe,
	.id_table = apds9702_id,
};
module_i2c_driver(apds9702_driver);

MODULE_DESCRIPTION("Avago APDS-9702 IR Proximity Sensor IIO Driver");
MODULE_LICENSE("GPL");
