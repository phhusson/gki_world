// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S2MPB03 camera sub-PMIC regulator driver (7 LDOs over I2C).
 */

#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>

#define S2MPB03_REG_PMIC_ID	0x00
#define S2MPB03_REG_STATUS	0x01
#define S2MPB03_REG_CTRL	0x02
#define S2MPB03_REG_LDO1_CTRL	0x03
#define S2MPB03_REG_LDO2_CTRL	0x04
#define S2MPB03_REG_LDO3_CTRL	0x05
#define S2MPB03_REG_LDO4_CTRL	0x06
#define S2MPB03_REG_LDO5_CTRL	0x07
#define S2MPB03_REG_LDO6_CTRL	0x08
#define S2MPB03_REG_LDO7_CTRL	0x09
#define S2MPB03_REG_LDO_SLEW2	0x0b

#define S2MPB03_LDO_ENABLE_MASK	0x80
#define S2MPB03_LDO_VSEL_MASK	0x3f
#define S2MPB03_LDO_N_VOLTAGES	64

static const struct regulator_ops s2mpb03_ldo_ops = {
	.list_voltage		= regulator_list_voltage_linear,
	.map_voltage		= regulator_map_voltage_linear,
	.is_enabled		= regulator_is_enabled_regmap,
	.enable			= regulator_enable_regmap,
	.disable		= regulator_disable_regmap,
	.get_voltage_sel	= regulator_get_voltage_sel_regmap,
	.set_voltage_sel	= regulator_set_voltage_sel_regmap,
};

#define S2MPB03_LDO_DESC(_id, _min, _step) {			\
	.name		= "s2mpb03-ldo" #_id,			\
	.of_match	= "s2mpb03-ldo" #_id,			\
	.regulators_node = "regulators",			\
	.id		= (_id) - 1,				\
	.ops		= &s2mpb03_ldo_ops,			\
	.type		= REGULATOR_VOLTAGE,			\
	.owner		= THIS_MODULE,				\
	.min_uV		= (_min),				\
	.uV_step	= (_step),				\
	.n_voltages	= S2MPB03_LDO_N_VOLTAGES,		\
	.vsel_reg	= S2MPB03_REG_LDO##_id##_CTRL,		\
	.vsel_mask	= S2MPB03_LDO_VSEL_MASK,		\
	.enable_reg	= S2MPB03_REG_LDO##_id##_CTRL,		\
	.enable_mask	= S2MPB03_LDO_ENABLE_MASK,		\
	.enable_time	= 150,					\
}

static const struct regulator_desc s2mpb03_regulators[] = {
	S2MPB03_LDO_DESC(1,  700000, 12500),
	S2MPB03_LDO_DESC(2,  700000, 12500),
	S2MPB03_LDO_DESC(3,  700000, 25000),
	S2MPB03_LDO_DESC(4,  700000, 12500),
	S2MPB03_LDO_DESC(5, 1800000, 25000),
	S2MPB03_LDO_DESC(6, 1800000, 25000),
	S2MPB03_LDO_DESC(7, 1800000, 25000),
};

static const struct regmap_config s2mpb03_regmap_config = {
	.reg_bits	= 8,
	.val_bits	= 8,
	.max_register	= S2MPB03_REG_LDO_SLEW2,
};

static int s2mpb03_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct regmap *regmap;
	unsigned int id = 0;
	int i, ret;

	regmap = devm_regmap_init_i2c(client, &s2mpb03_regmap_config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	ret = regmap_read(regmap, S2MPB03_REG_PMIC_ID, &id);
	if (ret) {
		dev_err(dev, "failed to read S2MPB03 ID: %d\n", ret);
		return ret;
	}
	dev_info(dev, "S2MPB03 camera PMIC id=0x%02x\n", id);

	for (i = 0; i < ARRAY_SIZE(s2mpb03_regulators); i++) {
		struct regulator_config config = {
			.dev = dev,
			.regmap = regmap,
		};
		struct regulator_dev *rdev;

		rdev = devm_regulator_register(dev, &s2mpb03_regulators[i],
					       &config);
		if (IS_ERR(rdev)) {
			ret = PTR_ERR(rdev);
			dev_err(dev, "failed to register %s: %d\n",
				s2mpb03_regulators[i].name, ret);
			return ret;
		}
	}

	return 0;
}

static const struct of_device_id s2mpb03_of_match[] = {
	{ .compatible = "samsung,s2mpb03pmic" },
	{ .compatible = "samsung,s2mpb03" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mpb03_of_match);

static const struct i2c_device_id s2mpb03_id[] = {
	{ "s2mpb03", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, s2mpb03_id);

static struct i2c_driver s2mpb03_driver = {
	.driver = {
		.name = "s2mpb03-regulator",
		.of_match_table = s2mpb03_of_match,
	},
	.probe = s2mpb03_probe,
	.id_table = s2mpb03_id,
};
module_i2c_driver(s2mpb03_driver);

MODULE_DESCRIPTION("Samsung S2MPB03 camera PMIC regulator driver");
MODULE_LICENSE("GPL");
