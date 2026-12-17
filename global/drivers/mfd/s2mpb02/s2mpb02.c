// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S2MPB02 camera PMIC (MFD + regulators).
 *
 * The S2MPB02 sits on the S10e camera-PMIC I2C bus (hsi2c24) and supplies
 * the camera rails.  Mainline has no driver for it, so this small
 * out-of-tree module parses the "regulators" node and registers the rails
 * with the standard regulator framework.  The parent PMIC (S2MPS19) feeds
 * it; its own register map is 8-bit addressed with 8-bit values.
 */

#include <linux/i2c.h>
#include <linux/led-class-flash.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>

/* Flash LED control registers. */
#define S2MPB02_REG_FLED_CTRL1	0x12
#define S2MPB02_REG_FLED_CTRL2	0x13
#define S2MPB02_REG_FLED_CUR1	0x14
#define S2MPB02_REG_FLED_TIME1	0x15

#define S2MPB02_FLED_MODE_MASK	0xc0
#define S2MPB02_FLED_OFF	0x00
#define S2MPB02_FLED_FLASH_ON	0x80
#define S2MPB02_FLED_TORCH_ON	0xc0
#define S2MPB02_FLED_LV_EN_MASK	0x08
#define S2MPB02_FLED_LV_VOUT	0x07
#define S2MPB02_FLED_FLASH_MASK	0xf0
#define S2MPB02_FLED_TORCH_MASK	0x0f

#define S2MPB02_FLASH_MIN_UA	150000
#define S2MPB02_FLASH_MAX_UA	1550000
#define S2MPB02_FLASH_STEP_UA	100000
#define S2MPB02_FLASH_DEF_UA	1250000

#define S2MPB02_TIMEOUT_MIN_US	62500
#define S2MPB02_TIMEOUT_MAX_US	1000000
#define S2MPB02_TIMEOUT_STEP_US	62500
#define S2MPB02_TIMEOUT_DEF_US	500000

/* Buck/BB control registers. */
#define S2MPB02_REG_B1CTRL1	0x0b
#define S2MPB02_REG_B1CTRL2	0x0c
#define S2MPB02_REG_B2CTRL1	0x0d
#define S2MPB02_REG_B2CTRL2	0x0e
#define S2MPB02_REG_BB1CTRL1	0x0f
#define S2MPB02_REG_BB1CTRL2	0x10

/* LDO1..LDO18 control registers (enable in bit 7, selector in bits 0..6). */
#define S2MPB02_REG_L1CTRL	0x1e
#define S2MPB02_REG_L2CTRL	0x1f
#define S2MPB02_REG_L3CTRL	0x20
#define S2MPB02_REG_L4CTRL	0x21
#define S2MPB02_REG_L5CTRL	0x22
#define S2MPB02_REG_L6CTRL	0x23
#define S2MPB02_REG_L7CTRL	0x24
#define S2MPB02_REG_L8CTRL	0x25
#define S2MPB02_REG_L9CTRL	0x26
#define S2MPB02_REG_L10CTRL	0x27
#define S2MPB02_REG_L11CTRL	0x28
#define S2MPB02_REG_L12CTRL	0x29
#define S2MPB02_REG_L13CTRL	0x2a
#define S2MPB02_REG_L14CTRL	0x2b
#define S2MPB02_REG_L15CTRL	0x2c
#define S2MPB02_REG_L16CTRL	0x2d
#define S2MPB02_REG_L17CTRL	0x2e
#define S2MPB02_REG_L18CTRL	0x2f

#define S2MPB02_LDO_ENABLE	BIT(7)
#define S2MPB02_LDO_VSEL_MASK	0x7f
#define S2MPB02_BUCK_ENABLE	0xc0

struct s2mpb02 {
	struct regmap *regmap;
	struct mutex fled_lock;
	struct led_classdev_flash fled_cdev;
	bool has_flash;
};

static struct s2mpb02 *s2mpb02_global;

static u8 s2mpb02_flash_ua_to_sel(u32 ua)
{
	if (ua <= S2MPB02_FLASH_MIN_UA)
		return 1;
	if (ua >= S2MPB02_FLASH_MAX_UA)
		return 15;
	return (u8)(((ua - S2MPB02_FLASH_MIN_UA) / S2MPB02_FLASH_STEP_UA) + 1);
}

static u8 s2mpb02_timeout_us_to_sel(u32 us)
{
	if (us <= S2MPB02_TIMEOUT_MIN_US)
		return 0;
	if (us >= S2MPB02_TIMEOUT_MAX_US)
		return 15;
	return (u8)((us - S2MPB02_TIMEOUT_MIN_US) / S2MPB02_TIMEOUT_STEP_US);
}

int s2mpb02_set_flash_current(int intensity_ma)
{
	struct s2mpb02 *pmic = s2mpb02_global;
	u8 sel;
	int ret;

	if (!pmic)
		return -ENODEV;

	sel = s2mpb02_flash_ua_to_sel((u32)intensity_ma * 1000u);
	mutex_lock(&pmic->fled_lock);
	ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_CUR1,
				 S2MPB02_FLED_FLASH_MASK, sel << 4);
	mutex_unlock(&pmic->fled_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(s2mpb02_set_flash_current);

int s2mpb02_set_torch_current(bool torch_mode, bool change_current,
			      int intensity_ma)
{
	struct s2mpb02 *pmic = s2mpb02_global;
	u8 sel;
	int ret;

	if (!pmic)
		return -ENODEV;

	if (change_current)
		sel = clamp_t(int, intensity_ma / 20, 1, 15);
	else
		sel = torch_mode ? 6 : 12;

	mutex_lock(&pmic->fled_lock);
	ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_CUR1,
				 S2MPB02_FLED_TORCH_MASK, sel);
	mutex_unlock(&pmic->fled_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(s2mpb02_set_torch_current);

static int s2mpb02_torch_brightness_set(struct led_classdev *led_cdev,
					enum led_brightness brightness)
{
	struct led_classdev_flash *fled_cdev = lcdev_to_flcdev(led_cdev);
	struct s2mpb02 *pmic = container_of(fled_cdev, struct s2mpb02, fled_cdev);
	int ret;

	mutex_lock(&pmic->fled_lock);
	if (brightness == LED_OFF) {
		ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_CTRL1,
					 S2MPB02_FLED_MODE_MASK,
					 S2MPB02_FLED_OFF);
	} else {
		u8 sel = clamp_t(int, brightness, 1, 15);

		ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_CUR1,
					 S2MPB02_FLED_TORCH_MASK, sel);
		if (!ret)
			ret = regmap_update_bits(pmic->regmap,
						 S2MPB02_REG_FLED_TIME1,
						 S2MPB02_FLED_TORCH_MASK, 0x0f);
		if (!ret)
			ret = regmap_update_bits(pmic->regmap,
						 S2MPB02_REG_FLED_CTRL1,
						 S2MPB02_FLED_MODE_MASK,
						 S2MPB02_FLED_TORCH_ON);
	}
	mutex_unlock(&pmic->fled_lock);
	return ret;
}

static int s2mpb02_flash_brightness_set(struct led_classdev_flash *fled_cdev,
					u32 brightness)
{
	struct s2mpb02 *pmic = container_of(fled_cdev, struct s2mpb02, fled_cdev);
	u8 sel = s2mpb02_flash_ua_to_sel(brightness);
	int ret;

	mutex_lock(&pmic->fled_lock);
	ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_CUR1,
				 S2MPB02_FLED_FLASH_MASK, sel << 4);
	mutex_unlock(&pmic->fled_lock);
	return ret;
}

static int s2mpb02_flash_timeout_set(struct led_classdev_flash *fled_cdev,
				     u32 timeout)
{
	struct s2mpb02 *pmic = container_of(fled_cdev, struct s2mpb02, fled_cdev);
	u8 sel = s2mpb02_timeout_us_to_sel(timeout);
	int ret;

	mutex_lock(&pmic->fled_lock);
	ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_TIME1,
				 S2MPB02_FLED_FLASH_MASK, sel << 4);
	mutex_unlock(&pmic->fled_lock);
	return ret;
}

static int s2mpb02_flash_strobe_set(struct led_classdev_flash *fled_cdev,
				    bool state)
{
	struct s2mpb02 *pmic = container_of(fled_cdev, struct s2mpb02, fled_cdev);
	int ret;

	mutex_lock(&pmic->fled_lock);
	/* Always drop to OFF first so consecutive strobes re-arm the timer. */
	ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_CTRL1,
				 S2MPB02_FLED_MODE_MASK, S2MPB02_FLED_OFF);
	if (!ret && state) {
		u8 csel = s2mpb02_flash_ua_to_sel(fled_cdev->brightness.val);
		u8 tsel = s2mpb02_timeout_us_to_sel(fled_cdev->timeout.val);

		ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_CUR1,
					 S2MPB02_FLED_FLASH_MASK, csel << 4);
		if (!ret)
			ret = regmap_update_bits(pmic->regmap,
						 S2MPB02_REG_FLED_TIME1,
						 S2MPB02_FLED_FLASH_MASK,
						 tsel << 4);
		if (!ret)
			ret = regmap_update_bits(pmic->regmap,
						 S2MPB02_REG_FLED_CTRL1,
						 S2MPB02_FLED_MODE_MASK,
						 S2MPB02_FLED_FLASH_ON);
	}
	mutex_unlock(&pmic->fled_lock);
	return ret;
}

static int s2mpb02_flash_strobe_get(struct led_classdev_flash *fled_cdev,
				    bool *state)
{
	struct s2mpb02 *pmic = container_of(fled_cdev, struct s2mpb02, fled_cdev);
	unsigned int val = 0;
	int ret;

	mutex_lock(&pmic->fled_lock);
	ret = regmap_read(pmic->regmap, S2MPB02_REG_FLED_CTRL1, &val);
	mutex_unlock(&pmic->fled_lock);
	if (ret)
		return ret;

	*state = (val & S2MPB02_FLED_MODE_MASK) == S2MPB02_FLED_FLASH_ON;
	return 0;
}

static int s2mpb02_flash_fault_get(struct led_classdev_flash *fled_cdev,
				   u32 *fault)
{
	*fault = 0;
	return 0;
}

static const struct led_flash_ops s2mpb02_flash_ops = {
	.flash_brightness_set	= s2mpb02_flash_brightness_set,
	.strobe_set		= s2mpb02_flash_strobe_set,
	.strobe_get		= s2mpb02_flash_strobe_get,
	.timeout_set		= s2mpb02_flash_timeout_set,
	.fault_get		= s2mpb02_flash_fault_get,
};

static int s2mpb02_flash_init(struct device *dev, struct s2mpb02 *pmic)
{
	struct device_node *flash_np;
	struct led_classdev_flash *fled = &pmic->fled_cdev;
	struct led_classdev *lcdev = &fled->led_cdev;
	struct led_init_data init_data = { };
	int ret;

	flash_np = of_get_child_by_name(dev->of_node, "flash");
	if (!flash_np)
		flash_np = of_get_child_by_name(dev->of_node, "torch");
	if (!flash_np)
		return 0;

	/* Disable LV mode, set 3.0 V LV threshold, default currents/timeouts. */
	ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_CTRL1,
				 S2MPB02_FLED_MODE_MASK |
				 S2MPB02_FLED_LV_EN_MASK |
				 S2MPB02_FLED_LV_VOUT,
				 S2MPB02_FLED_OFF | 0x01);
	if (!ret)
		ret = regmap_update_bits(pmic->regmap, S2MPB02_REG_FLED_CTRL2,
					 S2MPB02_FLED_TORCH_MASK, 0x04);
	if (!ret)
		ret = regmap_write(pmic->regmap, S2MPB02_REG_FLED_CUR1,
				   (s2mpb02_flash_ua_to_sel(S2MPB02_FLASH_DEF_UA) << 4) |
				   0x0c);
	if (!ret)
		ret = regmap_write(pmic->regmap, S2MPB02_REG_FLED_TIME1,
				   (s2mpb02_timeout_us_to_sel(S2MPB02_TIMEOUT_DEF_US) << 4) |
				   0x0f);
	if (ret) {
		dev_err(dev, "failed to configure S2MPB02 FLED: %d\n", ret);
		of_node_put(flash_np);
		return ret;
	}

	lcdev->name = "white:flash";
	lcdev->max_brightness = 15;
	lcdev->brightness_set_blocking = s2mpb02_torch_brightness_set;
	lcdev->flags |= LED_DEV_CAP_FLASH;

	fled->ops = &s2mpb02_flash_ops;
	fled->brightness.min = S2MPB02_FLASH_MIN_UA;
	fled->brightness.max = S2MPB02_FLASH_MAX_UA;
	fled->brightness.step = S2MPB02_FLASH_STEP_UA;
	fled->brightness.val = S2MPB02_FLASH_DEF_UA;
	fled->timeout.min = S2MPB02_TIMEOUT_MIN_US;
	fled->timeout.max = S2MPB02_TIMEOUT_MAX_US;
	fled->timeout.step = S2MPB02_TIMEOUT_STEP_US;
	fled->timeout.val = S2MPB02_TIMEOUT_DEF_US;

	init_data.fwnode = of_fwnode_handle(flash_np);
	ret = devm_led_classdev_flash_register_ext(dev, fled, &init_data);
	of_node_put(flash_np);
	if (ret) {
		dev_err(dev, "failed to register S2MPB02 flash LED: %d\n", ret);
		return ret;
	}

	pmic->has_flash = true;
	dev_info(dev, "registered S2MPB02 back flash LED (%s)\n", lcdev->name);
	return 0;
}

static int s2mpb02_enable(struct regulator_dev *rdev)
{
	struct s2mpb02 *pmic = rdev_get_drvdata(rdev);

	return regmap_update_bits(pmic->regmap, rdev->desc->enable_reg,
				  rdev->desc->enable_mask,
				  rdev->desc->enable_mask);
}

static int s2mpb02_disable(struct regulator_dev *rdev)
{
	struct s2mpb02 *pmic = rdev_get_drvdata(rdev);

	return regmap_update_bits(pmic->regmap, rdev->desc->enable_reg,
				  rdev->desc->enable_mask, 0);
}

static int s2mpb02_is_enabled(struct regulator_dev *rdev)
{
	struct s2mpb02 *pmic = rdev_get_drvdata(rdev);
	unsigned int val;
	int ret;

	ret = regmap_read(pmic->regmap, rdev->desc->enable_reg, &val);
	if (ret)
		return ret;

	return !!(val & rdev->desc->enable_mask);
}

static int s2mpb02_get_voltage_sel(struct regulator_dev *rdev)
{
	struct s2mpb02 *pmic = rdev_get_drvdata(rdev);
	unsigned int val;
	int ret;

	ret = regmap_read(pmic->regmap, rdev->desc->vsel_reg, &val);
	if (ret)
		return ret;

	return val & rdev->desc->vsel_mask;
}

static int s2mpb02_set_voltage_sel(struct regulator_dev *rdev,
				   unsigned int sel)
{
	struct s2mpb02 *pmic = rdev_get_drvdata(rdev);

	return regmap_update_bits(pmic->regmap, rdev->desc->vsel_reg,
				  rdev->desc->vsel_mask, sel);
}

static const struct regulator_ops s2mpb02_ldo_ops = {
	.enable			= s2mpb02_enable,
	.disable		= s2mpb02_disable,
	.is_enabled		= s2mpb02_is_enabled,
	.get_voltage_sel	= s2mpb02_get_voltage_sel,
	.set_voltage_sel	= s2mpb02_set_voltage_sel,
	.list_voltage		= regulator_list_voltage_linear,
	.map_voltage		= regulator_map_voltage_linear,
};

static const struct regulator_ops s2mpb02_buck_ops = {
	.enable			= s2mpb02_enable,
	.disable		= s2mpb02_disable,
	.is_enabled		= s2mpb02_is_enabled,
	.get_voltage_sel	= s2mpb02_get_voltage_sel,
	.set_voltage_sel	= s2mpb02_set_voltage_sel,
	.list_voltage		= regulator_list_voltage_linear,
	.map_voltage		= regulator_map_voltage_linear,
};

#define S2MPB02_LDO_DESC(_id, _step) {					\
	.name		= "s2mpb02-ldo" #_id,				\
	.of_match	= "s2mpb02-ldo" #_id,				\
	.regulators_node = "regulators",				\
	.id		= (_id) - 1,					\
	.ops		= &s2mpb02_ldo_ops,				\
	.type		= REGULATOR_VOLTAGE,				\
	.owner		= THIS_MODULE,					\
	.min_uV		= 600000,					\
	.uV_step	= _step,					\
	.n_voltages	= 128,						\
	.vsel_reg	= S2MPB02_REG_L##_id##CTRL,			\
	.vsel_mask	= S2MPB02_LDO_VSEL_MASK,			\
	.enable_reg	= S2MPB02_REG_L##_id##CTRL,			\
	.enable_mask	= S2MPB02_LDO_ENABLE,				\
	.enable_time	= 180,						\
}

#define S2MPB02_BUCK_DESC(_name, _id, _en, _vsel, _min, _step, _time) {	\
	.name		= _name,					\
	.of_match	= _name,					\
	.regulators_node = "regulators",				\
	.id		= _id,						\
	.ops		= &s2mpb02_buck_ops,				\
	.type		= REGULATOR_VOLTAGE,				\
	.owner		= THIS_MODULE,					\
	.min_uV		= _min,						\
	.uV_step	= _step,					\
	.n_voltages	= 256,						\
	.vsel_reg	= _vsel,					\
	.vsel_mask	= 0xff,						\
	.enable_reg	= _en,						\
	.enable_mask	= S2MPB02_BUCK_ENABLE,				\
	.enable_time	= _time,					\
}

static const struct regulator_desc s2mpb02_regulators[] = {
	/* LDO1..LDO5 have a 12.5 mV step, LDO6..LDO18 a 25 mV step. */
	S2MPB02_LDO_DESC(1, 12500),
	S2MPB02_LDO_DESC(2, 12500),
	S2MPB02_LDO_DESC(3, 12500),
	S2MPB02_LDO_DESC(4, 12500),
	S2MPB02_LDO_DESC(5, 12500),
	S2MPB02_LDO_DESC(6, 25000),
	S2MPB02_LDO_DESC(7, 25000),
	S2MPB02_LDO_DESC(8, 25000),
	S2MPB02_LDO_DESC(9, 25000),
	S2MPB02_LDO_DESC(10, 25000),
	S2MPB02_LDO_DESC(11, 25000),
	S2MPB02_LDO_DESC(12, 25000),
	S2MPB02_LDO_DESC(13, 25000),
	S2MPB02_LDO_DESC(14, 25000),
	S2MPB02_LDO_DESC(15, 25000),
	S2MPB02_LDO_DESC(16, 25000),
	S2MPB02_LDO_DESC(17, 25000),
	S2MPB02_LDO_DESC(18, 25000),

	S2MPB02_BUCK_DESC("s2mpb02-buck1", 18, S2MPB02_REG_B1CTRL1,
			  S2MPB02_REG_B1CTRL2, 400000, 6250, 100),
	S2MPB02_BUCK_DESC("s2mpb02-buck2", 19, S2MPB02_REG_B2CTRL1,
			  S2MPB02_REG_B2CTRL2, 400000, 6250, 100),
	S2MPB02_BUCK_DESC("s2mpb02-bb", 20, S2MPB02_REG_BB1CTRL1,
			  S2MPB02_REG_BB1CTRL2, 2600000, 12500, 210),
};

static const struct regmap_config s2mpb02_regmap_config = {
	.reg_bits	= 8,
	.val_bits	= 8,
	.max_register	= 0x40,
};

static int s2mpb02_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct device_node *regs, *np;
	struct s2mpb02 *pmic;
	int i, ret;

	pmic = devm_kzalloc(dev, sizeof(*pmic), GFP_KERNEL);
	if (!pmic)
		return -ENOMEM;

	mutex_init(&pmic->fled_lock);
	pmic->regmap = devm_regmap_init_i2c(client, &s2mpb02_regmap_config);
	if (IS_ERR(pmic->regmap))
		return PTR_ERR(pmic->regmap);

	s2mpb02_global = pmic;

	regs = of_get_child_by_name(dev->of_node, "regulators");
	if (!regs) {
		dev_err(dev, "missing regulators node\n");
		return -ENODEV;
	}

	for (i = 0; i < ARRAY_SIZE(s2mpb02_regulators); i++) {
		const struct regulator_desc *desc = &s2mpb02_regulators[i];
		struct regulator_config config = { };
		struct regulator_dev *rdev;

		np = of_get_child_by_name(regs, desc->of_match);
		if (!np)
			continue;

		config.dev = dev;
		config.regmap = pmic->regmap;
		config.of_node = np;
		config.driver_data = pmic;

		rdev = devm_regulator_register(dev, desc, &config);
		of_node_put(np);
		if (IS_ERR(rdev)) {
			ret = PTR_ERR(rdev);
			dev_err(dev, "failed to register %s: %d\n",
				desc->name, ret);
			of_node_put(regs);
			return ret;
		}
	}

	of_node_put(regs);

	ret = s2mpb02_flash_init(dev, pmic);
	if (ret)
		return ret;

	return 0;
}

static const struct i2c_device_id s2mpb02_id[] = {
	{ "s2mpb02", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, s2mpb02_id);

static const struct of_device_id s2mpb02_of_match[] = {
	{ .compatible = "samsung,s2mpb02" },
	{ .compatible = "s2mpb02,s2mpb02mfd" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mpb02_of_match);

static struct i2c_driver s2mpb02_driver = {
	.driver = {
		.name		= "s2mpb02",
		.of_match_table	= s2mpb02_of_match,
	},
	.probe		= s2mpb02_probe,
	.id_table	= s2mpb02_id,
};
module_i2c_driver(s2mpb02_driver);

MODULE_DESCRIPTION("Samsung S2MPB02 camera PMIC regulators");
MODULE_AUTHOR("gki_world");
MODULE_LICENSE("GPL");
