// SPDX-License-Identifier: GPL-2.0-only
/*
 * Standard IIO exposure for the BCM47752 sensor hub.
 *
 * Only the sensors the driver has a parser for are exposed; the channels are
 * ordinary IIO channels with raw values and a scale, so iio-sensor-proxy and
 * the usual tools work without vendor sysfs.
 */

#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>

#include "bcm47752.h"

/* 4096 counts per g. */
#define BCM47752_ACCEL_SCALE_VAL	0
#define BCM47752_ACCEL_SCALE_MICRO	2394
/* The hub reports about 603.6 nrad/s per count. */
#define BCM47752_GYRO_SCALE_VAL		0
#define BCM47752_GYRO_SCALE_NANO	604

static int bcm47752_read_raw(struct iio_dev *indio,
			     struct iio_chan_spec const *chan,
			     int *val, int *val2, long mask)
{
	struct bcm47752 *priv = dev_get_drvdata(&indio->dev);
	int axis = chan->channel2 - IIO_MOD_X;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (axis < 0 || axis > 2)
			return -EINVAL;
		switch (chan->type) {
		case IIO_ACCEL:
			if (!priv->accel_valid)
				return -ENODATA;
			*val = priv->accel[axis];
			return IIO_VAL_INT;
		case IIO_ANGL_VEL:
			if (!priv->gyro_valid)
				return -ENODATA;
			*val = priv->gyro[axis];
			return IIO_VAL_INT;
		default:
			return -EINVAL;
		}
	case IIO_CHAN_INFO_SCALE:
		if (chan->type == IIO_ACCEL) {
			*val = BCM47752_ACCEL_SCALE_VAL;
			*val2 = BCM47752_ACCEL_SCALE_MICRO;
			return IIO_VAL_INT_PLUS_MICRO;
		}
		if (chan->type == IIO_ANGL_VEL) {
			*val = BCM47752_GYRO_SCALE_VAL;
			*val2 = BCM47752_GYRO_SCALE_NANO;
			return IIO_VAL_INT_PLUS_NANO;
		}
		return -EINVAL;
	default:
		return -EINVAL;
	}
}

static const struct iio_info bcm47752_iio_info = {
	.read_raw = bcm47752_read_raw,
};

#define BCM47752_ACCEL_CHAN(_mod) {					\
	.type = IIO_ACCEL,						\
	.modified = 1,							\
	.channel2 = (_mod),						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |			\
			      BIT(IIO_CHAN_INFO_SCALE),			\
	.scan_type = { .sign = 's', .realbits = 16, .storagebits = 16 }, \
}

#define BCM47752_GYRO_CHAN(_mod) {					\
	.type = IIO_ANGL_VEL,						\
	.modified = 1,							\
	.channel2 = (_mod),						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |			\
			      BIT(IIO_CHAN_INFO_SCALE),			\
	.scan_type = { .sign = 's', .realbits = 32, .storagebits = 32 }, \
}

static const struct iio_chan_spec bcm47752_channels[] = {
	BCM47752_ACCEL_CHAN(IIO_MOD_X),
	BCM47752_ACCEL_CHAN(IIO_MOD_Y),
	BCM47752_ACCEL_CHAN(IIO_MOD_Z),
	BCM47752_GYRO_CHAN(IIO_MOD_X),
	BCM47752_GYRO_CHAN(IIO_MOD_Y),
	BCM47752_GYRO_CHAN(IIO_MOD_Z),
};

int bcm47752_iio_register(struct bcm47752 *priv)
{
	struct iio_dev *indio;

	indio = devm_iio_device_alloc(priv->dev, 0);
	if (!indio)
		return -ENOMEM;

	indio->name = "bcm47752";
	indio->modes = INDIO_DIRECT_MODE;
	indio->info = &bcm47752_iio_info;
	indio->channels = bcm47752_channels;
	indio->num_channels = ARRAY_SIZE(bcm47752_channels);
	iio_device_set_drvdata(indio, priv);
	priv->indio = indio;

	return devm_iio_device_register(priv->dev, indio);
}
