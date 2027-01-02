// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal IIO distance/probe driver for STMicroelectronics VL53L1X ToF sensor
 * (16-bit big-endian register addresses).
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#define VL53L1_REG_SOFT_RESET		0x0000
#define VL53L1_REG_GPIO_TIO_HV_STATUS	0x0031
#define VL53L1_REG_INT_CLEAR		0x0086
#define VL53L1_REG_MODE_START		0x0087
#define VL53L1_REG_RANGE_STATUS		0x0089
#define VL53L1_REG_RANGE_MM_HI		0x0096
#define VL53L1_REG_FIRMWARE_SYS_STATUS	0x00e5
#define VL53L1_REG_MODEL_ID		0x010f
#define VL53L1_REG_MODULE_TYPE		0x0110

#define VL53L1_MODEL_ID_VAL		0xea
#define VL53L1_MODULE_TYPE_VAL		0xcc

struct vl53l1_data {
	struct i2c_client *client;
	struct gpio_desc *reset_gpio;
	struct regulator *vdd;
	struct completion drdy;
	struct mutex lock;
};

static irqreturn_t vl53l1_irq_handler(int irq, void *data)
{
	struct vl53l1_data *d = data;

	complete(&d->drdy);
	return IRQ_HANDLED;
}

static int vl53l1_read_buf(struct i2c_client *client, u16 reg, u8 *buf, size_t len)
{
	u8 abuf[2] = { reg >> 8, reg & 0xff };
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
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, 2);
	return ret == 2 ? 0 : (ret < 0 ? ret : -EIO);
}

static int vl53l1_write_u8(struct i2c_client *client, u16 reg, u8 val)
{
	u8 buf[3] = { reg >> 8, reg & 0xff, val };
	int ret;

	ret = i2c_master_send(client, buf, sizeof(buf));
	return ret == sizeof(buf) ? 0 : (ret < 0 ? ret : -EIO);
}

#define VL53L1_REG_CFG_START		0x002d

/* Standard ST VL53L1X default configuration for registers 0x002d..0x0087. */
static const u8 vl53l1_default_config[91] = {
	0x00, 0x00, 0x00, 0x11, 0x02, 0x00, 0x02, 0x08, /* 0x2d..0x34 */
	0x00, 0x08, 0x10, 0x01, 0x01, 0x00, 0x00, 0x00, /* 0x35..0x3c */
	0x00, 0xff, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, /* 0x3d..0x44 */
	0x00, 0x20, 0x0b, 0x00, 0x00, 0x02, 0x0a, 0x21, /* 0x45..0x4c */
	0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0xc8, /* 0x4d..0x54 */
	0x00, 0x00, 0x38, 0xff, 0x01, 0x00, 0x08, 0x00, /* 0x55..0x5c */
	0x00, 0x01, 0xcc, 0x0f, 0x01, 0xf1, 0x0d, 0x01, /* 0x5d..0x64 */
	0x68, 0x00, 0x80, 0x08, 0xb8, 0x00, 0x00, 0x00, /* 0x65..0x6c */
	0x00, 0x0f, 0x89, 0x00, 0x00, 0x00, 0x00, 0x00, /* 0x6d..0x74 */
	0x00, 0x00, 0x01, 0x0f, 0x0d, 0x0e, 0x0e, 0x00, /* 0x75..0x7c */
	0x00, 0x02, 0xc7, 0xff, 0x9b, 0x00, 0x00, 0x00, /* 0x7d..0x84 */
	0x01, 0x00, 0x00,                               /* 0x85..0x87 */
};

static int vl53l1_power_up(struct vl53l1_data *d)
{
	u8 boot = 0;
	int ret, i;

	if (d->vdd) {
		ret = regulator_enable(d->vdd);
		if (ret)
			return ret;
	}
	if (d->reset_gpio) {
		gpiod_set_value_cansleep(d->reset_gpio, 0);
		usleep_range(2000, 3000);
		gpiod_set_value_cansleep(d->reset_gpio, 1);
		usleep_range(5000, 8000);
	}
	for (i = 0; i < 20; i++) {
		if (vl53l1_read_buf(d->client, VL53L1_REG_FIRMWARE_SYS_STATUS,
				    &boot, 1) == 0 && (boot & 1))
			break;
		usleep_range(2000, 3000);
	}
	for (i = 0; i < ARRAY_SIZE(vl53l1_default_config); i++)
		vl53l1_write_u8(d->client, VL53L1_REG_CFG_START + i,
				vl53l1_default_config[i]);
	vl53l1_write_u8(d->client, VL53L1_REG_INT_CLEAR, 0x01);
	vl53l1_write_u8(d->client, VL53L1_REG_MODE_START, 0x40);
	return 0;
}

static void vl53l1_power_down(struct vl53l1_data *d)
{
	vl53l1_write_u8(d->client, VL53L1_REG_MODE_START, 0x00);
	if (d->reset_gpio)
		gpiod_set_value_cansleep(d->reset_gpio, 0);
	if (d->vdd)
		regulator_disable(d->vdd);
}

static int vl53l1_read_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan,
			   int *val, int *val2, long mask)
{
	struct vl53l1_data *d = iio_priv(indio_dev);
	u8 mm[2] = {0}, status = 0, hv = 0;
	int ret;
	long waited = 0;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	mutex_lock(&d->lock);
	reinit_completion(&d->drdy);
	ret = vl53l1_power_up(d);
	if (ret) {
		mutex_unlock(&d->lock);
		return ret;
	}
	if (d->client->irq > 0) {
		enable_irq(d->client->irq);
		waited = wait_for_completion_timeout(&d->drdy,
						     msecs_to_jiffies(250));
		disable_irq(d->client->irq);
	} else {
		msleep(100);
	}
	vl53l1_read_buf(d->client, VL53L1_REG_GPIO_TIO_HV_STATUS, &hv, 1);
	vl53l1_read_buf(d->client, VL53L1_REG_RANGE_STATUS, &status, 1);
	ret = vl53l1_read_buf(d->client, VL53L1_REG_RANGE_MM_HI, mm, 2);
	vl53l1_write_u8(d->client, VL53L1_REG_INT_CLEAR, 0x01);
	vl53l1_power_down(d);
	mutex_unlock(&d->lock);
	dev_dbg(&d->client->dev,
		"read: waited=%ld hv=0x%02x status=0x%02x mm=%u\n",
		waited, hv, status, ((unsigned int)mm[0] << 8) | mm[1]);
	if (ret)
		return ret;

	*val = ((int)mm[0] << 8) | mm[1];
	return IIO_VAL_INT;
}

static const struct iio_chan_spec vl53l1_channels[] = {
	{
		.type = IIO_DISTANCE,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

static const struct iio_info vl53l1_info = {
	.read_raw = vl53l1_read_raw,
};

static int vl53l1_probe(struct i2c_client *client)
{
	struct iio_dev *indio_dev;
	struct vl53l1_data *d;
	struct regulator *vdd;
	u8 id[2] = {0}, boot = 0;
	int ret, i;

	vdd = devm_regulator_get_optional(&client->dev, "vdd");
	if (IS_ERR(vdd)) {
		if (PTR_ERR(vdd) != -ENODEV)
			return dev_err_probe(&client->dev, PTR_ERR(vdd),
					     "failed to get vdd\n");
		vdd = NULL;
	}

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*d));
	if (!indio_dev)
		return -ENOMEM;

	d = iio_priv(indio_dev);
	d->client = client;
	d->vdd = vdd;
	init_completion(&d->drdy);
	mutex_init(&d->lock);

	if (client->irq > 0) {
		ret = devm_request_irq(&client->dev, client->irq,
				       vl53l1_irq_handler,
				       IRQF_TRIGGER_FALLING | IRQF_NO_AUTOEN,
				       "stmvl53l1", d);
		if (ret)
			return dev_err_probe(&client->dev, ret,
					     "failed to request irq\n");
	}

	d->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(d->reset_gpio))
		return PTR_ERR(d->reset_gpio);

	if (vdd) {
		ret = regulator_enable(vdd);
		if (ret)
			return dev_err_probe(&client->dev, ret,
					     "failed to enable vdd\n");
	}
	if (d->reset_gpio) {
		gpiod_set_value_cansleep(d->reset_gpio, 0);
		usleep_range(2000, 3000);
		gpiod_set_value_cansleep(d->reset_gpio, 1);
		usleep_range(5000, 8000);
	}

	ret = vl53l1_read_buf(client, VL53L1_REG_MODEL_ID, id, 2);
	if (ret) {
		if (vdd)
			regulator_disable(vdd);
		return dev_err_probe(&client->dev, ret, "failed to read MODEL_ID\n");
	}

	for (i = 0; i < 20; i++) {
		if (vl53l1_read_buf(client, VL53L1_REG_FIRMWARE_SYS_STATUS, &boot, 1) == 0 &&
		    (boot & 1))
			break;
		usleep_range(2000, 3000);
	}

	/* Keep ToF laser and supply off until userspace reads distance. */
	vl53l1_power_down(d);

	indio_dev->name = "stmvl53l1";
	indio_dev->info = &vl53l1_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = vl53l1_channels;
	indio_dev->num_channels = ARRAY_SIZE(vl53l1_channels);

	ret = devm_iio_device_register(&client->dev, indio_dev);
	if (ret)
		return ret;

	dev_info(&client->dev, "VL53L1X ToF ready (id=0x%02x%02x boot=0x%02x)\n",
		 id[0], id[1], boot);
	return 0;
}

static const struct of_device_id vl53l1_of_match[] = {
	{ .compatible = "st,stmvl53l1" },
	{ }
};
MODULE_DEVICE_TABLE(of, vl53l1_of_match);

static struct i2c_driver vl53l1_driver = {
	.driver = {
		.name = "stmvl53l1-tof",
		.of_match_table = vl53l1_of_match,
	},
	.probe = vl53l1_probe,
};
module_i2c_driver(vl53l1_driver);

MODULE_DESCRIPTION("Minimal IIO distance driver for STMicro VL53L1X ToF sensor");
MODULE_LICENSE("GPL");
