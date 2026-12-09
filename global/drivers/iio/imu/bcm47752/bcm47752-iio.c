// SPDX-License-Identifier: GPL-2.0-only
/*
 * Standard IIO exposure for the BCM47752 sensor hub.
 *
 * One IIO device carries the accelerometer, gyroscope, magnetometer,
 * barometer, ambient light and proximity channels; each read returns the
 * latest hub sample with a scale, so no vendor sysfs is needed.
 */

#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>

#include "bcm47752.h"

/* Accelerometer: 4096 counts per g, in m/s^2. */
#define ACCEL_SCALE_MICRO	2394
/* Gyroscope: ~603.6 nrad/s per count. */
#define GYRO_SCALE_NANO		604
/* Magnetometer: ~0.0714 uT = 0.000714 G per count. */
#define MAG_SCALE_MICRO		714
/* Barometer: 1/4096 hPa = 2.4414e-5 kPa per count. */
#define PRESS_SCALE_NANO	24414
/* Temperature: 1/100 C = 0.010 C per count. */
#define TEMP_SCALE_MICRO	10000

static int bcm47752_read_raw(struct iio_dev *indio,
			     struct iio_chan_spec const *chan,
			     int *val, int *val2, long mask)
{
	struct bcm47752 *priv = dev_get_drvdata(&indio->dev);
	int axis = chan->channel2 - IIO_MOD_X;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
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
		case IIO_MAGN:
			if (!priv->mag_valid)
				return -ENODATA;
			*val = priv->mag[axis];
			return IIO_VAL_INT;
		case IIO_PRESSURE:
			if (!priv->pressure_valid)
				return -ENODATA;
			*val = priv->pressure;
			return IIO_VAL_INT;
		case IIO_TEMP:
			if (!priv->pressure_valid)
				return -ENODATA;
			*val = priv->temperature;
			return IIO_VAL_INT;
		case IIO_LIGHT:
			if (!priv->light_valid)
				return -ENODATA;
			*val = priv->lux;
			return IIO_VAL_INT;
		case IIO_PROXIMITY:
			if (!priv->prox_valid)
				return -ENODATA;
			/* detect 0 = far, 1 = near, 255 = use the ADC. */
			*val = priv->prox == 1 ||
			       (priv->prox != 0 &&
				priv->prox_adc >= priv->prox_near);
			return IIO_VAL_INT;
		default:
			return -EINVAL;
		}
	case IIO_CHAN_INFO_SCALE:
		switch (chan->type) {
		case IIO_ACCEL:
			*val = 0;
			*val2 = ACCEL_SCALE_MICRO;
			return IIO_VAL_INT_PLUS_MICRO;
		case IIO_ANGL_VEL:
			*val = 0;
			*val2 = GYRO_SCALE_NANO;
			return IIO_VAL_INT_PLUS_NANO;
		case IIO_MAGN:
			*val = 0;
			*val2 = MAG_SCALE_MICRO;
			return IIO_VAL_INT_PLUS_MICRO;
		case IIO_PRESSURE:
			*val = 0;
			*val2 = PRESS_SCALE_NANO;
			return IIO_VAL_INT_PLUS_NANO;
		case IIO_TEMP:
			*val = 0;
			*val2 = TEMP_SCALE_MICRO;
			return IIO_VAL_INT_PLUS_MICRO;
		case IIO_LIGHT:
		case IIO_PROXIMITY:
			*val = 1;
			*val2 = 0;
			return IIO_VAL_INT;
		default:
			return -EINVAL;
		}
	default:
		return -EINVAL;
	}
}

static const struct iio_info bcm47752_iio_info = {
	.read_raw = bcm47752_read_raw,
};

#define BCM47752_AXIS(_type, _mod, _bits, _sign) {			\
	.type = (_type),						\
	.modified = 1,							\
	.channel2 = (_mod),						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |			\
			      BIT(IIO_CHAN_INFO_SCALE),			\
	.scan_type = { .sign = (_sign), .realbits = (_bits),		\
		       .storagebits = (_bits) },			\
}

#define BCM47752_SINGLE(_type, _bits, _sign) {				\
	.type = (_type),						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |			\
			      BIT(IIO_CHAN_INFO_SCALE),			\
	.scan_type = { .sign = (_sign), .realbits = (_bits),		\
		       .storagebits = (_bits) },			\
}

static const struct iio_chan_spec bcm47752_channels[] = {
	BCM47752_AXIS(IIO_ACCEL, IIO_MOD_X, 16, 's'),
	BCM47752_AXIS(IIO_ACCEL, IIO_MOD_Y, 16, 's'),
	BCM47752_AXIS(IIO_ACCEL, IIO_MOD_Z, 16, 's'),
	BCM47752_AXIS(IIO_ANGL_VEL, IIO_MOD_X, 32, 's'),
	BCM47752_AXIS(IIO_ANGL_VEL, IIO_MOD_Y, 32, 's'),
	BCM47752_AXIS(IIO_ANGL_VEL, IIO_MOD_Z, 32, 's'),
	BCM47752_AXIS(IIO_MAGN, IIO_MOD_X, 16, 's'),
	BCM47752_AXIS(IIO_MAGN, IIO_MOD_Y, 16, 's'),
	BCM47752_AXIS(IIO_MAGN, IIO_MOD_Z, 16, 's'),
	BCM47752_SINGLE(IIO_PRESSURE, 32, 's'),
	BCM47752_SINGLE(IIO_TEMP, 16, 's'),
	BCM47752_SINGLE(IIO_LIGHT, 32, 'u'),
	BCM47752_SINGLE(IIO_PROXIMITY, 8, 'u'),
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
