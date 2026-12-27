// SPDX-License-Identifier: GPL-2.0-only
/*
 * Texas Instruments / National Semiconductor LM3561 camera flash/torch LED driver.
 *
 * Register map and current/timeout ranges derived from Sony Mobile's
 * drivers/misc/lm3561.c and board-rio-grande.c on Sony Xperia U (ST25i / kumquat).
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/led-class-flash.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>

#define LM3561_REG_ENABLE		0x10
#define LM3561_REG_INDICATOR		0x12
#define LM3561_REG_GPIO			0x20
#define LM3561_REG_VIN_MONITOR		0x80
#define LM3561_REG_TORCH_BRIGHT		0xa0
#define LM3561_REG_FLASH_BRIGHT		0xb0
#define LM3561_REG_FLASH_DURATION	0xc0
#define LM3561_REG_FLAG			0xd0
#define LM3561_REG_CFG_1		0xe0
#define LM3561_REG_CFG_2		0xf0

#define LM3561_ENABLE_MODE_MASK		0x03
#define LM3561_MODE_SHUTDOWN		0x00
#define LM3561_MODE_INDICATOR		0x01
#define LM3561_MODE_TORCH		0x02
#define LM3561_MODE_FLASH		0x03

#define LM3561_TORCH_BRIGHT_MASK	0x07
#define LM3561_FLASH_BRIGHT_MASK	0x0f
#define LM3561_FLASH_DURATION_MASK	0x1f
#define LM3561_FLASH_CL_1500MA		BIT(5)
#define LM3561_CFG1_STROBE_EN		BIT(2)

#define LM3561_FLAG_TIMEOUT		BIT(0)
#define LM3561_FLAG_OVERTEMP		BIT(1)
#define LM3561_FLAG_LED_FAULT		BIT(2)
#define LM3561_FLAG_OVP			BIT(3)
#define LM3561_FLAG_UVLO		BIT(4)
#define LM3561_FLAG_IVFM		BIT(5)

#define LM3561_TORCH_MIN_UA		18000
#define LM3561_TORCH_MAX_UA		149600
#define LM3561_TORCH_STEP_UA		18800

#define LM3561_FLASH_MIN_UA		36000
#define LM3561_FLASH_MAX_UA		600000
#define LM3561_FLASH_STEP_UA		37600

#define LM3561_TIMEOUT_MIN_US		32000
#define LM3561_TIMEOUT_MAX_US		1024000
#define LM3561_TIMEOUT_STEP_US		32000

struct lm3561_led {
	struct led_classdev_flash fled_cdev;
	struct i2c_client *client;
	struct gpio_desc *enable_gpio;
	struct mutex lock;

	u32 torch_max_ua;
	u32 flash_max_ua;
	u32 flash_max_timeout_us;
	u32 flash_current_ua;
	u32 flash_timeout_us;
	u8 cl_bits;
};

static struct lm3561_led *fled_to_lm3561(struct led_classdev_flash *fled_cdev)
{
	return container_of(fled_cdev, struct lm3561_led, fled_cdev);
}

static int lm3561_modify_reg(struct i2c_client *client, u8 reg, u8 mask, u8 val)
{
	int cur = i2c_smbus_read_byte_data(client, reg);

	if (cur < 0)
		return cur;

	return i2c_smbus_write_byte_data(client, reg, (cur & ~mask) | (val & mask));
}

static int lm3561_brightness_set(struct led_classdev *cdev,
				 enum led_brightness brightness)
{
	struct led_classdev_flash *fled_cdev = lcdev_to_flcdev(cdev);
	struct lm3561_led *led = fled_to_lm3561(fled_cdev);
	int ret;

	mutex_lock(&led->lock);

	if (brightness == LED_OFF) {
		ret = lm3561_modify_reg(led->client, LM3561_REG_ENABLE,
					LM3561_ENABLE_MODE_MASK,
					LM3561_MODE_SHUTDOWN);
		goto out;
	}

	ret = lm3561_modify_reg(led->client, LM3561_REG_TORCH_BRIGHT,
				LM3561_TORCH_BRIGHT_MASK,
				(brightness - 1) & LM3561_TORCH_BRIGHT_MASK);
	if (ret)
		goto out;

	ret = lm3561_modify_reg(led->client, LM3561_REG_ENABLE,
				LM3561_ENABLE_MODE_MASK,
				LM3561_MODE_TORCH);
out:
	mutex_unlock(&led->lock);
	return ret;
}

static int lm3561_flash_brightness_set(struct led_classdev_flash *fled_cdev,
				       u32 brightness)
{
	struct lm3561_led *led = fled_to_lm3561(fled_cdev);
	u8 val;
	int ret;

	brightness = clamp(brightness, (u32)LM3561_FLASH_MIN_UA,
			   led->flash_max_ua);
	val = (brightness - LM3561_FLASH_MIN_UA) / LM3561_FLASH_STEP_UA;
	if (val > LM3561_FLASH_BRIGHT_MASK)
		val = LM3561_FLASH_BRIGHT_MASK;

	mutex_lock(&led->lock);
	led->flash_current_ua = brightness;
	ret = lm3561_modify_reg(led->client, LM3561_REG_FLASH_BRIGHT,
				LM3561_FLASH_BRIGHT_MASK, val);
	mutex_unlock(&led->lock);
	return ret;
}

static int lm3561_flash_timeout_set(struct led_classdev_flash *fled_cdev,
				    u32 timeout)
{
	struct lm3561_led *led = fled_to_lm3561(fled_cdev);
	u8 val;
	int ret;

	timeout = clamp(timeout, (u32)LM3561_TIMEOUT_MIN_US,
			led->flash_max_timeout_us);
	val = (timeout - LM3561_TIMEOUT_MIN_US) / LM3561_TIMEOUT_STEP_US;
	if (val > LM3561_FLASH_DURATION_MASK)
		val = LM3561_FLASH_DURATION_MASK;

	mutex_lock(&led->lock);
	led->flash_timeout_us = timeout;
	ret = i2c_smbus_write_byte_data(led->client, LM3561_REG_FLASH_DURATION,
					led->cl_bits | val);
	mutex_unlock(&led->lock);
	return ret;
}

static int lm3561_strobe_set(struct led_classdev_flash *fled_cdev, bool state)
{
	struct lm3561_led *led = fled_to_lm3561(fled_cdev);
	int ret;

	mutex_lock(&led->lock);

	/* Clear any stale latched fault flags before triggering */
	i2c_smbus_read_byte_data(led->client, LM3561_REG_FLAG);

	ret = lm3561_modify_reg(led->client, LM3561_REG_ENABLE,
				LM3561_ENABLE_MODE_MASK,
				state ? LM3561_MODE_FLASH : LM3561_MODE_SHUTDOWN);

	mutex_unlock(&led->lock);
	return ret;
}

static int lm3561_strobe_get(struct led_classdev_flash *fled_cdev, bool *state)
{
	struct lm3561_led *led = fled_to_lm3561(fled_cdev);
	int val;

	mutex_lock(&led->lock);
	val = i2c_smbus_read_byte_data(led->client, LM3561_REG_ENABLE);
	mutex_unlock(&led->lock);
	if (val < 0)
		return val;

	*state = (val & LM3561_ENABLE_MODE_MASK) == LM3561_MODE_FLASH;
	return 0;
}

static int lm3561_fault_get(struct led_classdev_flash *fled_cdev, u32 *fault)
{
	struct lm3561_led *led = fled_to_lm3561(fled_cdev);
	u32 f = 0;
	int flags;

	mutex_lock(&led->lock);
	flags = i2c_smbus_read_byte_data(led->client, LM3561_REG_FLAG);
	mutex_unlock(&led->lock);
	if (flags < 0)
		return flags;

	if (flags & LM3561_FLAG_TIMEOUT)
		f |= LED_FAULT_TIMEOUT;
	if (flags & LM3561_FLAG_OVERTEMP)
		f |= LED_FAULT_OVER_TEMPERATURE;
	if (flags & LM3561_FLAG_LED_FAULT)
		f |= LED_FAULT_SHORT_CIRCUIT;
	if (flags & LM3561_FLAG_OVP)
		f |= LED_FAULT_OVER_VOLTAGE;
	if (flags & LM3561_FLAG_UVLO)
		f |= LED_FAULT_UNDER_VOLTAGE;
	if (flags & LM3561_FLAG_IVFM)
		f |= LED_FAULT_INPUT_VOLTAGE;

	*fault = f;
	return 0;
}

static const struct led_flash_ops lm3561_flash_ops = {
	.flash_brightness_set	= lm3561_flash_brightness_set,
	.strobe_set		= lm3561_strobe_set,
	.strobe_get		= lm3561_strobe_get,
	.timeout_set		= lm3561_flash_timeout_set,
	.fault_get		= lm3561_fault_get,
};

static int lm3561_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct lm3561_led *led;
	struct fwnode_handle *child;
	struct led_init_data init_data = {};
	struct led_classdev *led_cdev;
	struct led_flash_setting *setting;
	u32 current_limit_ua = 1000000;
	int flags, ret;

	led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;

	led->client = client;
	mutex_init(&led->lock);
	i2c_set_clientdata(client, led);

	led->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(led->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(led->enable_gpio),
				     "failed to get enable GPIO\n");
	if (led->enable_gpio)
		usleep_range(20, 50);

	flags = i2c_smbus_read_byte_data(client, LM3561_REG_FLAG);
	if (flags < 0)
		return dev_err_probe(dev, flags,
				     "failed to read LM3561 flags\n");

	device_property_read_u32(dev, "ti,current-limit-microamp",
				 &current_limit_ua);
	led->cl_bits = (current_limit_ua >= 1500000) ? LM3561_FLASH_CL_1500MA : 0;

	child = device_get_next_child_node(dev, NULL);
	if (!child)
		return dev_err_probe(dev, -ENODEV, "missing LED child node\n");

	led->torch_max_ua = LM3561_TORCH_MAX_UA;
	led->flash_max_ua = LM3561_FLASH_MAX_UA;
	led->flash_max_timeout_us = LM3561_TIMEOUT_MAX_US;

	fwnode_property_read_u32(child, "led-max-microamp", &led->torch_max_ua);
	fwnode_property_read_u32(child, "flash-max-microamp", &led->flash_max_ua);
	fwnode_property_read_u32(child, "flash-max-timeout-us",
				 &led->flash_max_timeout_us);

	led->torch_max_ua = clamp(led->torch_max_ua, (u32)LM3561_TORCH_MIN_UA,
				  (u32)LM3561_TORCH_MAX_UA);
	led->flash_max_ua = clamp(led->flash_max_ua, (u32)LM3561_FLASH_MIN_UA,
				  (u32)LM3561_FLASH_MAX_UA);
	led->flash_max_timeout_us = clamp(led->flash_max_timeout_us,
					  (u32)LM3561_TIMEOUT_MIN_US,
					  (u32)LM3561_TIMEOUT_MAX_US);

	/* Put chip in shutdown, disable external strobe pin, set safe defaults */
	ret = i2c_smbus_write_byte_data(client, LM3561_REG_ENABLE,
					LM3561_MODE_SHUTDOWN);
	if (ret)
		goto err_put;

	ret = lm3561_modify_reg(client, LM3561_REG_CFG_1,
				LM3561_CFG1_STROBE_EN, 0);
	if (ret)
		goto err_put;

	led->flash_current_ua = min(led->flash_max_ua, (u32)300000);
	led->flash_timeout_us = min(led->flash_max_timeout_us, (u32)128000);

	led->fled_cdev.ops = &lm3561_flash_ops;

	setting = &led->fled_cdev.brightness;
	setting->min = LM3561_FLASH_MIN_UA;
	setting->max = led->flash_max_ua;
	setting->step = LM3561_FLASH_STEP_UA;
	setting->val = led->flash_current_ua;

	setting = &led->fled_cdev.timeout;
	setting->min = LM3561_TIMEOUT_MIN_US;
	setting->max = led->flash_max_timeout_us;
	setting->step = LM3561_TIMEOUT_STEP_US;
	setting->val = led->flash_timeout_us;

	ret = lm3561_flash_brightness_set(&led->fled_cdev, led->flash_current_ua);
	if (ret)
		goto err_put;
	ret = lm3561_flash_timeout_set(&led->fled_cdev, led->flash_timeout_us);
	if (ret)
		goto err_put;

	led_cdev = &led->fled_cdev.led_cdev;
	led_cdev->brightness_set_blocking = lm3561_brightness_set;
	led_cdev->max_brightness =
		(led->torch_max_ua - LM3561_TORCH_MIN_UA) / LM3561_TORCH_STEP_UA + 1;
	led_cdev->flags |= LED_DEV_CAP_FLASH;

	init_data.fwnode = child;
	init_data.devicename = client->name;
	init_data.default_label = "flash";

	ret = devm_led_classdev_flash_register_ext(dev, &led->fled_cdev,
						   &init_data);
	fwnode_handle_put(child);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register LM3561 flash LED\n");

	dev_info(dev, "detected TI LM3561 flash/torch controller (flags=0x%02x, torch_steps=%u)\n",
		 flags, led_cdev->max_brightness);
	return 0;

err_put:
	fwnode_handle_put(child);
	return dev_err_probe(dev, ret, "failed to initialize LM3561\n");
}

static void lm3561_remove(struct i2c_client *client)
{
	struct lm3561_led *led = i2c_get_clientdata(client);

	i2c_smbus_write_byte_data(client, LM3561_REG_ENABLE,
				  LM3561_MODE_SHUTDOWN);
	if (led->enable_gpio)
		gpiod_set_value_cansleep(led->enable_gpio, 0);
}

static const struct i2c_device_id lm3561_id[] = {
	{ "lm3561" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, lm3561_id);

static const struct of_device_id lm3561_of_match[] = {
	{ .compatible = "ti,lm3561" },
	{ }
};
MODULE_DEVICE_TABLE(of, lm3561_of_match);

static struct i2c_driver lm3561_driver = {
	.driver = {
		.name = "lm3561",
		.of_match_table = lm3561_of_match,
	},
	.probe = lm3561_probe,
	.remove = lm3561_remove,
	.id_table = lm3561_id,
};
module_i2c_driver(lm3561_driver);

MODULE_DESCRIPTION("TI/National LM3561 I2C camera flash and torch LED driver");
MODULE_LICENSE("GPL");
