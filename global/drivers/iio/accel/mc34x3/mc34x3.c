// SPDX-License-Identifier: GPL-2.0-only
/*
 * MEMSIC MC34x3 / MC3416 3-axis accelerometer.
 *
 * The MT6739 K-Touch i9 wires an MC3416 (chip ID 0xa0) to i2c1 at 0x4c,
 * with INTN routed to GPIO2 (mt-eint 2). It powers up in STANDBY; writing
 * MODE.OPCON=01 switches it to continuous sampling. X/Y/Z are 16-bit
 * little-endian two's complement values at 0x0d..0x12, 16384 LSB/g in
 * the default +/-2 g range.
 *
 * When an interrupt is provided in DT, the driver arms MC3416 Any-Motion
 * (ANYM) detection on INTN (push-pull, active-low) and supports waking the
 * system from deep suspend via enable_irq_wake().
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pm_wakeup.h>
#include <linux/property.h>

#define MC34X3_REG_INTR_STAT	0x04
#define MC34X3_REG_INTR_CTRL	0x06
#define MC34X3_REG_MODE		0x07
#define MC34X3_REG_SR		0x08
#define MC34X3_REG_MOTION_CTRL	0x09
#define MC34X3_REG_DATA		0x0d
#define MC34X3_REG_INTR_STAT_2	0x14
#define MC34X3_REG_CHIP_ID	0x18
#define MC34X3_REG_ANYM_TH_LSB	0x43
#define MC34X3_REG_ANYM_TH_MSB	0x44
#define MC34X3_REG_ANYM_DB	0x45

#define MC34X3_MODE_WAKE	0x01
#define MC34X3_MODE_STANDBY	0x03
#define MC34X3_MODE_IPP		BIT(6)	/* Push-pull INTN output */
#define MC34X3_MODE_IAH		BIT(7)	/* 0 = active-low, 1 = active-high */

#define MC3416_ANYM_EN		BIT(2)	/* MOTION_CTRL: Any-Motion engine */
#define MC3416_ANYM_INT_EN	BIT(2)	/* INTR_CTRL: Any-Motion IRQ */

#define MC34X3_LSB_PER_G	16384

static unsigned int anym_threshold = 0x0400;
module_param(anym_threshold, uint, 0644);
MODULE_PARM_DESC(anym_threshold,
		 "MC3416 Any-Motion threshold in LSB (default 0x0400 ~0.06g)");

static unsigned int anym_debounce = 2;
module_param(anym_debounce, uint, 0644);
MODULE_PARM_DESC(anym_debounce,
		 "MC3416 Any-Motion debounce sample count (default 2)");

struct mc34x3_data {
	struct i2c_client *client;
	bool irq_wake_enabled;
	u8 mode_wake;
};

static int mc34x3_clear_irq(struct i2c_client *client)
{
	return i2c_smbus_write_byte_data(client, MC34X3_REG_INTR_STAT_2, 0x00);
}

static int mc34x3_config_anym_irq(struct i2c_client *client)
{
	int ret;

	/* Standby required to safely update INTR_CTRL / MOTION_CTRL / ANYM_* */
	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_MODE,
					MC34X3_MODE_STANDBY);
	if (ret < 0)
		return ret;

	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_INTR_CTRL, 0x00);
	if (ret < 0)
		return ret;

	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_MOTION_CTRL, 0x00);
	if (ret < 0)
		return ret;

	mc34x3_clear_irq(client);

	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_ANYM_TH_LSB,
					anym_threshold & 0xff);
	if (ret < 0)
		return ret;

	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_ANYM_TH_MSB,
					(anym_threshold >> 8) & 0x7f);
	if (ret < 0)
		return ret;

	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_ANYM_DB,
					anym_debounce & 0xff);
	if (ret < 0)
		return ret;

	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_MOTION_CTRL,
					MC3416_ANYM_EN);
	if (ret < 0)
		return ret;

	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_INTR_CTRL,
					MC3416_ANYM_INT_EN);
	if (ret < 0)
		return ret;

	return mc34x3_clear_irq(client);
}

static irqreturn_t mc34x3_irq_thread(int irq, void *dev_id)
{
	struct mc34x3_data *data = dev_id;
	int st;

	st = i2c_smbus_read_byte_data(data->client, MC34X3_REG_INTR_STAT);
	mc34x3_clear_irq(data->client);

	if (st < 0)
		return IRQ_HANDLED;

	dev_dbg(&data->client->dev, "motion irq stat=0x%02x\n", st);
	if (device_may_wakeup(&data->client->dev))
		pm_wakeup_event(&data->client->dev, 0);

	return IRQ_HANDLED;
}

static int mc34x3_read_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan,
			   int *val, int *val2, long mask)
{
	struct mc34x3_data *data = iio_priv(indio_dev);
	u8 buf[6];
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		ret = i2c_smbus_write_byte_data(data->client, MC34X3_REG_MODE,
						data->mode_wake);
		if (ret < 0)
			return ret;
		msleep(20);
		ret = i2c_smbus_read_i2c_block_data(data->client,
						    MC34X3_REG_DATA,
						    sizeof(buf), buf);
		i2c_smbus_write_byte_data(data->client, MC34X3_REG_MODE,
					  MC34X3_MODE_STANDBY);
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
	bool wakeup;
	int chip_id;
	int ret;

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;
	data->mode_wake = MC34X3_MODE_WAKE;
	i2c_set_clientdata(client, data);

	chip_id = i2c_smbus_read_byte_data(client, MC34X3_REG_CHIP_ID);
	if (chip_id < 0)
		return dev_err_probe(&client->dev, chip_id,
				     "cannot read chip id\n");

	if (client->irq > 0) {
		data->mode_wake = MC34X3_MODE_IPP | MC34X3_MODE_WAKE;
		ret = mc34x3_config_anym_irq(client);
		if (ret < 0)
			dev_warn(&client->dev,
				 "failed to configure ANYM IRQ: %d\n", ret);
	}

	ret = i2c_smbus_write_byte_data(client, MC34X3_REG_MODE,
					data->mode_wake);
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

	/* Return to STANDBY at idle; wake on demand in read_raw()/suspend(). */
	i2c_smbus_write_byte_data(client, MC34X3_REG_MODE,
				  MC34X3_MODE_STANDBY);

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(&client->dev, client->irq,
						NULL, mc34x3_irq_thread,
						IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
						"mc34x3", data);
		if (ret) {
			dev_warn(&client->dev,
				 "failed to request IRQ %d: %d\n",
				 client->irq, ret);
		} else {
			wakeup = device_property_read_bool(&client->dev,
							   "wakeup-source");
			device_init_wakeup(&client->dev, wakeup);
		}
	}

	indio_dev->name = "mc34x3";
	indio_dev->info = &mc34x3_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = mc34x3_channels;
	indio_dev->num_channels = ARRAY_SIZE(mc34x3_channels);

	ret = devm_iio_device_register(&client->dev, indio_dev);
	if (ret)
		return ret;

	dev_info(&client->dev,
		 "MC34x3 accelerometer, chip id 0x%02x (irq=%d)\n",
		 chip_id, client->irq);

	return 0;
}

static void mc34x3_remove(struct i2c_client *client)
{
	i2c_smbus_write_byte_data(client, MC34X3_REG_INTR_CTRL, 0x00);
	i2c_smbus_write_byte_data(client, MC34X3_REG_MOTION_CTRL, 0x00);
	i2c_smbus_write_byte_data(client, MC34X3_REG_MODE,
				  MC34X3_MODE_STANDBY);
}

static int mc34x3_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct mc34x3_data *data = i2c_get_clientdata(client);

	if (client->irq > 0 && device_may_wakeup(dev)) {
		i2c_smbus_write_byte_data(client, MC34X3_REG_MODE,
					  data->mode_wake);
		mc34x3_clear_irq(client);
		if (!enable_irq_wake(client->irq))
			data->irq_wake_enabled = true;
	}

	return 0;
}

static int mc34x3_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct mc34x3_data *data = i2c_get_clientdata(client);

	if (data->irq_wake_enabled) {
		disable_irq_wake(client->irq);
		data->irq_wake_enabled = false;
	}
	if (client->irq > 0) {
		mc34x3_clear_irq(client);
		i2c_smbus_write_byte_data(client, MC34X3_REG_MODE,
					  MC34X3_MODE_STANDBY);
	}

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mc34x3_pm_ops, mc34x3_suspend, mc34x3_resume);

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
		.pm = pm_sleep_ptr(&mc34x3_pm_ops),
	},
	.probe = mc34x3_probe,
	.remove = mc34x3_remove,
	.id_table = mc34x3_id,
};
module_i2c_driver(mc34x3_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MEMSIC MC34x3 / MC3416 3-axis accelerometer");
