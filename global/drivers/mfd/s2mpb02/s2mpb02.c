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
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>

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
};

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

	pmic->regmap = devm_regmap_init_i2c(client, &s2mpb02_regmap_config);
	if (IS_ERR(pmic->regmap))
		return PTR_ERR(pmic->regmap);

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
