// SPDX-License-Identifier: GPL-2.0-only
/*
 * AMS TCS3407 / TCS3408 ambient light, RGB color temperature, and flicker
 * detection sensor IIO driver.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>

#define TCS3407_REG_ENABLE	0x80
#define TCS3407_REG_ATIME	0x81
#define TCS3407_REG_AUXID	0x90
#define TCS3407_REG_REVID	0x91
#define TCS3407_REG_ID		0x92
#define TCS3407_REG_STATUS	0x93
#define TCS3407_REG_ADATA0L	0x95	/* Clear */
#define TCS3407_REG_ADATA1L	0x97	/* Red */
#define TCS3407_REG_ADATA2L	0x99	/* Green */
#define TCS3407_REG_ADATA3L	0x9b	/* Blue */
#define TCS3407_REG_ADATA4L	0x9d	/* Wideband / IR */
#define TCS3407_REG_STATUS2	0xa3
#define TCS3407_REG_CFG0	0xa9
#define TCS3407_REG_CFG1	0xaa
#define TCS3407_REG_CFG3	0xac
#define TCS3407_REG_CFG8	0xb1
#define TCS3407_REG_ASTEPL	0xca
#define TCS3407_REG_ASTEPH	0xcb
#define TCS3407_REG_AZ_CONFIG	0xd6
#define TCS3407_REG_FD_CFG0	0xd7
#define TCS3407_REG_FD_CFG1	0xd8
#define TCS3407_REG_FD_CFG2	0xd9
#define TCS3407_REG_FD_CFG3	0xda
#define TCS3407_REG_FD_STATUS	0xdb

#define TCS3407_DEVICE_ID	0x18

#define TCS3407_ENABLE_PON	BIT(0)
#define TCS3407_ENABLE_AEN	BIT(1)
#define TCS3407_ENABLE_FDEN	BIT(6)

#define TCS3407_STATUS2_AVALID	BIT(6)

#define TCS3407_CFG1_AGAIN_MASK	0x1f

#define TCS3407_FD_100HZ	BIT(0)
#define TCS3407_FD_120HZ	BIT(1)
#define TCS3407_FD_100HZ_VALID	BIT(2)
#define TCS3407_FD_120HZ_VALID	BIT(3)
#define TCS3407_FD_MEAS_VALID	BIT(5)

/* Integration step default: ASTEP=999 => 2.78 ms per ATIME count. */
#define TCS3407_ASTEP_DEFAULT	999
#define TCS3407_STEP_US		2780
#define TCS3407_ATIME_DEFAULT	17	/* 18 * 2.78 ms = 50.04 ms */
#define TCS3407_AGAIN_DEFAULT	6	/* 32x */

struct tcs3407_data {
	struct i2c_client *client;
	struct regmap *regmap;
	struct mutex lock;
	u8 atime;
	u8 again;
};

/* AGAIN register 0..9 -> 0.5x, 1x, 2x, 4x, 8x, 16x, 32x, 64x, 128x, 256x */
static const int tcs3407_gain_table[][2] = {
	{ 0, 500000 },
	{ 1, 0 },
	{ 2, 0 },
	{ 4, 0 },
	{ 8, 0 },
	{ 16, 0 },
	{ 32, 0 },
	{ 64, 0 },
	{ 128, 0 },
	{ 256, 0 },
};

static int tcs3407_wait_avalid(struct tcs3407_data *data)
{
	unsigned int st = 0;
	int tries = 20;
	int ret;

	while (tries--) {
		ret = regmap_read(data->regmap, TCS3407_REG_STATUS2, &st);
		if (ret)
			return ret;
		if (st & TCS3407_STATUS2_AVALID)
			return 0;
		usleep_range(5000, 6000);
	}
	return 0;
}

static int tcs3407_read_crgbw(struct tcs3407_data *data, u16 out[5])
{
	__le16 raw[5];
	int ret, i;

	ret = tcs3407_wait_avalid(data);
	if (ret)
		return ret;

	ret = regmap_bulk_read(data->regmap, TCS3407_REG_ADATA0L,
			       raw, sizeof(raw));
	if (ret)
		return ret;

	for (i = 0; i < 5; i++)
		out[i] = le16_to_cpu(raw[i]);

	return 0;
}

/*
 * Approximate correlated color temperature (Kelvin) from linear RGB counts
 * using McCamy's cubic approximation in integer arithmetic.
 */
static int tcs3407_compute_cct(u16 r, u16 g, u16 b)
{
	s64 x, y, z, sum;
	s64 n, n2, n3, cct;

	if (!r && !g && !b)
		return 0;

	/* Standard sRGB -> CIE XYZ (scaled by 10000). */
	x = 4124LL * r + 3576LL * g + 1805LL * b;
	y = 2126LL * r + 7152LL * g +  722LL * b;
	z =  193LL * r + 1192LL * g + 9505LL * b;
	sum = x + y + z;
	if (sum <= 0)
		return 0;

	/* Chromaticity coordinates (scaled by 10000). */
	{
		s64 xc = div64_s64(x * 10000LL, sum);
		s64 yc = div64_s64(y * 10000LL, sum);
		s64 denom = 1858LL - yc;

		if (denom == 0)
			return 0;
		/* n = (xc - 0.3320) / (0.1858 - yc), scaled by 1000. */
		n = div64_s64((xc - 3320LL) * 1000LL, denom);
	}

	n2 = (n * n) / 1000LL;
	n3 = (n2 * n) / 1000LL;
	cct = (449LL * n3) / 1000LL + (3525LL * n2) / 1000LL +
	      (6823LL * n) / 1000LL + 5520LL;
	if (cct < 1000)
		cct = 1000;
	if (cct > 20000)
		cct = 20000;

	return (int)cct;
}

static int tcs3407_compute_lux(struct tcs3407_data *data, const u16 ch[5])
{
	u32 int_us = (u32)(data->atime + 1) * TCS3407_STEP_US;
	u32 gain_x2 = (data->again == 0) ? 1u : (1u << data->again);
	u64 num, den;

	/*
	 * Photopic luminance weighted RGB scaled to lux using AMS TCS3407
	 * glass attenuation / counts-per-lux approximation.
	 */
	num = (2126ULL * ch[1] + 7152ULL * ch[2] + 722ULL * ch[3]) * 2000ULL;
	den = (u64)int_us * gain_x2;
	if (!den)
		return 0;

	return (int)div64_u64(num, den);
}

static int tcs3407_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct tcs3407_data *data = iio_priv(indio_dev);
	u16 ch[5];
	int ret;

	mutex_lock(&data->lock);

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		ret = tcs3407_read_crgbw(data, ch);
		if (!ret) {
			*val = ch[chan->scan_index];
			ret = IIO_VAL_INT;
		}
		break;
	case IIO_CHAN_INFO_PROCESSED:
		ret = tcs3407_read_crgbw(data, ch);
		if (ret)
			break;
		if (chan->type == IIO_LIGHT) {
			*val = tcs3407_compute_lux(data, ch);
			ret = IIO_VAL_INT;
		} else if (chan->type == IIO_CCT) {
			*val = tcs3407_compute_cct(ch[1], ch[2], ch[3]);
			ret = IIO_VAL_INT;
		} else {
			ret = -EINVAL;
		}
		break;
	case IIO_CHAN_INFO_HARDWAREGAIN:
		*val = tcs3407_gain_table[data->again][0];
		*val2 = tcs3407_gain_table[data->again][1];
		ret = IIO_VAL_INT_PLUS_MICRO;
		break;
	case IIO_CHAN_INFO_INT_TIME: {
		u32 us = (u32)(data->atime + 1) * TCS3407_STEP_US;

		*val = us / 1000000;
		*val2 = us % 1000000;
		ret = IIO_VAL_INT_PLUS_MICRO;
		break;
	}
	default:
		ret = -EINVAL;
		break;
	}

	mutex_unlock(&data->lock);
	return ret;
}

static int tcs3407_write_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan,
			     int val, int val2, long mask)
{
	struct tcs3407_data *data = iio_priv(indio_dev);
	int ret = -EINVAL;
	int i;

	mutex_lock(&data->lock);

	switch (mask) {
	case IIO_CHAN_INFO_HARDWAREGAIN:
		for (i = 0; i < ARRAY_SIZE(tcs3407_gain_table); i++) {
			if (val == tcs3407_gain_table[i][0] &&
			    val2 == tcs3407_gain_table[i][1]) {
				ret = regmap_update_bits(data->regmap,
							 TCS3407_REG_CFG1,
							 TCS3407_CFG1_AGAIN_MASK,
							 i);
				if (!ret)
					data->again = i;
				break;
			}
		}
		break;
	case IIO_CHAN_INFO_INT_TIME: {
		u32 us = (u32)val * 1000000u + (u32)val2;
		u32 steps = clamp_t(u32, DIV_ROUND_CLOSEST(us, TCS3407_STEP_US),
				    1, 256);

		ret = regmap_write(data->regmap, TCS3407_REG_ATIME, steps - 1);
		if (!ret)
			data->atime = steps - 1;
		break;
	}
	default:
		break;
	}

	mutex_unlock(&data->lock);
	return ret;
}

static ssize_t flicker_hz_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct tcs3407_data *data = iio_priv(indio_dev);
	unsigned int st = 0;
	int hz = 0;
	int ret;

	mutex_lock(&data->lock);
	ret = regmap_read(data->regmap, TCS3407_REG_FD_STATUS, &st);
	mutex_unlock(&data->lock);
	if (ret)
		return ret;

	if ((st & TCS3407_FD_100HZ_VALID) && (st & TCS3407_FD_100HZ))
		hz = 100;
	else if ((st & TCS3407_FD_120HZ_VALID) && (st & TCS3407_FD_120HZ))
		hz = 120;

	return sysfs_emit(buf, "%d\n", hz);
}

static IIO_DEVICE_ATTR_RO(flicker_hz, 0);

static struct attribute *tcs3407_attrs[] = {
	&iio_dev_attr_flicker_hz.dev_attr.attr,
	NULL,
};

static const struct attribute_group tcs3407_attr_group = {
	.attrs = tcs3407_attrs,
};

#define TCS3407_INTENSITY_CHAN(_mod, _idx) {			\
	.type = IIO_INTENSITY,					\
	.modified = 1,						\
	.channel2 = (_mod),					\
	.scan_index = (_idx),					\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),		\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_HARDWAREGAIN) | \
				   BIT(IIO_CHAN_INFO_INT_TIME),	\
}

static const struct iio_chan_spec tcs3407_channels[] = {
	TCS3407_INTENSITY_CHAN(IIO_MOD_LIGHT_CLEAR, 0),
	TCS3407_INTENSITY_CHAN(IIO_MOD_LIGHT_RED,   1),
	TCS3407_INTENSITY_CHAN(IIO_MOD_LIGHT_GREEN, 2),
	TCS3407_INTENSITY_CHAN(IIO_MOD_LIGHT_BLUE,  3),
	TCS3407_INTENSITY_CHAN(IIO_MOD_LIGHT_IR,    4),
	{
		.type = IIO_LIGHT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
		.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_HARDWAREGAIN) |
					   BIT(IIO_CHAN_INFO_INT_TIME),
	},
	{
		.type = IIO_CCT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	},
};

static const struct iio_info tcs3407_info = {
	.read_raw = tcs3407_read_raw,
	.write_raw = tcs3407_write_raw,
	.attrs = &tcs3407_attr_group,
};

static const struct regmap_config tcs3407_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

static void tcs3407_power_off(void *arg)
{
	struct tcs3407_data *data = arg;

	regmap_write(data->regmap, TCS3407_REG_ENABLE, 0x00);
}

static int tcs3407_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct tcs3407_data *data;
	unsigned int id = 0, rev = 0;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;
	data->atime = TCS3407_ATIME_DEFAULT;
	data->again = TCS3407_AGAIN_DEFAULT;
	mutex_init(&data->lock);

	ret = devm_regulator_get_enable_optional(dev, "vddio");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to enable vddio\n");

	ret = devm_regulator_get_enable_optional(dev, "vdd");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to enable vdd\n");

	usleep_range(5000, 6000);

	data->regmap = devm_regmap_init_i2c(client, &tcs3407_regmap_config);
	if (IS_ERR(data->regmap))
		return PTR_ERR(data->regmap);

	ret = regmap_read(data->regmap, TCS3407_REG_ID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read device ID\n");
	ret = regmap_read(data->regmap, TCS3407_REG_REVID, &rev);
	if (ret)
		return ret;

	if (id != TCS3407_DEVICE_ID) {
		dev_err(dev, "unexpected TCS3407 ID 0x%02x (rev 0x%02x)\n",
			id, rev);
		return -ENODEV;
	}

	/* Power on oscillator, configure CRGBW + 100/120 Hz flicker detection. */
	ret = regmap_write(data->regmap, TCS3407_REG_ENABLE, TCS3407_ENABLE_PON);
	if (ret)
		return ret;
	usleep_range(1000, 1500);

	ret = regmap_write(data->regmap, TCS3407_REG_ASTEPL,
			   TCS3407_ASTEP_DEFAULT & 0xff);
	ret |= regmap_write(data->regmap, TCS3407_REG_ASTEPH,
			    (TCS3407_ASTEP_DEFAULT >> 8) & 0xff);
	ret |= regmap_write(data->regmap, TCS3407_REG_ATIME, data->atime);
	ret |= regmap_write(data->regmap, TCS3407_REG_CFG1, data->again);
	ret |= regmap_write(data->regmap, TCS3407_REG_AZ_CONFIG, 0xff);
	ret |= regmap_write(data->regmap, TCS3407_REG_FD_CFG0, 0x21);
	ret |= regmap_write(data->regmap, TCS3407_REG_FD_CFG1, 0x68);
	ret |= regmap_write(data->regmap, TCS3407_REG_FD_CFG2, 0x64);
	ret |= regmap_write(data->regmap, TCS3407_REG_FD_CFG3, 0x91);
	ret |= regmap_write(data->regmap, TCS3407_REG_ENABLE,
			    TCS3407_ENABLE_PON | TCS3407_ENABLE_AEN |
			    TCS3407_ENABLE_FDEN);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, tcs3407_power_off, data);
	if (ret)
		return ret;

	indio_dev->name = "tcs3407";
	indio_dev->info = &tcs3407_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = tcs3407_channels;
	indio_dev->num_channels = ARRAY_SIZE(tcs3407_channels);

	ret = devm_iio_device_register(dev, indio_dev);
	if (ret)
		return ret;

	dev_info(dev, "AMS TCS3407/3408 rear ALS/RGB/flicker sensor (id=0x%02x rev=0x%02x)\n",
		 id, rev);
	return 0;
}

static const struct of_device_id tcs3407_of_match[] = {
	{ .compatible = "ams,tcs3407" },
	{ .compatible = "ams,tcs3408" },
	{ }
};
MODULE_DEVICE_TABLE(of, tcs3407_of_match);

static const struct i2c_device_id tcs3407_id[] = {
	{ "tcs3407", 0 },
	{ "tcs3408", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tcs3407_id);

static struct i2c_driver tcs3407_driver = {
	.driver = {
		.name = "tcs3407",
		.of_match_table = tcs3407_of_match,
	},
	.probe = tcs3407_probe,
	.id_table = tcs3407_id,
};
module_i2c_driver(tcs3407_driver);

MODULE_DESCRIPTION("AMS TCS3407/TCS3408 ALS/RGB/flicker IIO driver");
MODULE_LICENSE("GPL");
