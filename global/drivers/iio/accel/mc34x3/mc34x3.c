// SPDX-License-Identifier: GPL-2.0-only
/*
 * MEMSIC MC34x3 3-axis accelerometer.
 *
 * The MT6739 K-Touch i9 wires an MC34x3 (chip ID 0xa0) to i2c1 at 0x4c.
 * It powers up in STANDBY; writing MODE.OPCON=01 switches it to continuous
 * sampling.  X/Y/Z are 16-bit little-endian two's complement values at
 * 0x0d..0x12, 16384 LSB/g in the default +/-2 g range.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/module.h>

#define MC34X3_REG_MODE		0x07
#define MC34X3_REG_DATA		0x0d
#define MC34X3_REG_CHIP_ID	0x18

#define MC34X3_MODE_WAKE	0x01
#define MC34X3_MODE_STANDBY	0x03
#define MC34X3_LSB_PER_G	16384

struct mc34x3_data {
	struct i2c_client *client;
};

static int mc34x3_read_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan,
			   int *val, int *val2, long mask)
{
	struct mc34x3_data *data = iio_priv(indio_dev);
	u8 buf[6];
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		ret = i2c_smbus_read_i2c_block_data(data->client,
						    MC34X3_REG_DATA,
						    sizeof(buf), buf);
		if (ret < 0)
			return ret;
		*val = (s16)(buf[chan->channel * 2] |
			     (buf[chan->channel * 2 + 1] << 8));
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		/* 1 g / 16384 LSB, expressed in m/s^2. */
		*val = 0;
		*val2 = 598;
		return IIO_VAL_INT_PLUS_MICRO;

	default:
		return -EINVAL;
	}
}

static const struct iio_info mc34x3_info = {
	.read_raw = mc34x3_read_raw,
};

#define MC34X3_CHANNEL(_axis, _index)				\
	{							\
		.type = IIO_ACCEL,				\
		.modified = 1,					\
		.channel2 = IIO_MOD_##_axis,			\
		.channel = _index,				\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |	\
				      BIT(IIO_CHAN_INFO_SCALE),	\
		.scan_index = _index,				\
		.scan_type = {					\
			.sign = 's',				\
			.realbits = 16,				\
			.storagebits = 16,			\
			.endianness = IIO_LE,			\
		},						\
	}

static const struct iio_chan_spec mc34x3_channels[] = {
	MC34X3_CHANNEL(X, 0),
	MC34X3_CHANNEL(Y, 1),
	MC34X3_CHANNEL(Z, 2),
};

static int mc34x3_probe(struct i2c_client *client)
{
	struct iio_dev *indio_dev;
	struct mc34x3_data *data;
	int chip_id;
	int ret;

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;

	chip_id = i2c_smbus_read_byte_data(client, MC34X3_REG_CHIP_ID);
	if (chip_id < 0)
		return dev_err_probe(&client->dev, chip_id,
				     "cannot read chip id\n");

	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_MODE,
					MC34X3_MODE_WAKE);
	if (ret < 0)
		return dev_err_probe(&client->dev, ret,
				     "cannot enter wake mode\n");

	msleep(20);
	{
		u8 buf[6];

		ret = i2c_smbus_read_i2c_block_data(client, MC34X3_REG_DATA,
						    sizeof(buf), buf);
		if (ret == sizeof(buf))
			dev_info(&client->dev, "x=%d y=%d z=%d\n",
				 (s16)(buf[0] | (buf[1] << 8)),
				 (s16)(buf[2] | (buf[3] << 8)),
				 (s16)(buf[4] | (buf[5] << 8)));
	}

	indio_dev->name = "mc34x3";
	indio_dev->info = &mc34x3_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = mc34x3_channels;
	indio_dev->num_channels = ARRAY_SIZE(mc34x3_channels);

	ret = devm_iio_device_register(&client->dev, indio_dev);
	if (ret)
		return ret;

	dev_info(&client->dev, "MC34x3 accelerometer, chip id 0x%02x\n",
		 chip_id);

	return 0;
}

static void mc34x3_remove(struct i2c_client *client)
{
	i2c_smbus_write_byte_data(client, MC34X3_REG_MODE,
				  MC34X3_MODE_STANDBY);
}

static const struct of_device_id mc34x3_of_match[] = {
	{ .compatible = "memsic,mc34x3" },
	{ .compatible = "mcube,mc34x3" },
	{ }
};
MODULE_DEVICE_TABLE(of, mc34x3_of_match);

static const struct i2c_device_id mc34x3_id[] = {
	{ "mc34x3", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mc34x3_id);

static struct i2c_driver mc34x3_driver = {
	.driver = {
		.name = "mc34x3",
		.of_match_table = mc34x3_of_match,
	},
	.probe = mc34x3_probe,
	.remove = mc34x3_remove,
	.id_table = mc34x3_id,
};
module_i2c_driver(mc34x3_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MEMSIC MC34x3 3-axis accelerometer");
