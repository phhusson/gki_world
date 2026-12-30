// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only Qualcomm SMB138x (SMB1381) parallel charger status driver
 * over 16-bit paged I2C PMIC regmap.
 */

#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>

#define SMB138X_REVID_DIG_MINOR		0x0102
#define SMB138X_REVID_DIG_MAJOR		0x0103
#define SMB138X_REVID_PERPH_TYPE	0x0104
#define SMB138X_REVID_PERPH_SUBTYPE	0x0105

#define SMB138X_REVID_TYPE_VAL		0x51
#define SMB138X_SUBTYPE_SMB1381		0x17

#define SMB138X_CHGR_STATUS_1		0x1006
#define SMB138X_CHGR_STEP_MASK		GENMASK(2, 0)
#define SMB138X_CHGR_TRICKLE		0x0
#define SMB138X_CHGR_PRECHARGE		0x1
#define SMB138X_CHGR_FAST		0x2
#define SMB138X_CHGR_TAPER		0x3
#define SMB138X_CHGR_TERMINATE		0x4
#define SMB138X_CHGR_INHIBIT		0x5
#define SMB138X_CHGR_DISABLE		0x6
#define SMB138X_CHGR_INVALID		0x7

#define SMB138X_CHGR_ENABLE_CMD		0x1042
#define SMB138X_CHGR_ENABLE_BIT		BIT(0)

#define SMB138X_USBIN_STATUS		0x1306
#define SMB138X_MISC_STATUS		0x1606

struct smb138x_chip {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	unsigned int subtype;
	unsigned int major;
	unsigned int minor;
};

static const struct regmap_config smb138x_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = 0x36ff,
};

static enum power_supply_property smb138x_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_MODEL_NAME,
};

static int smb138x_get_property(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct smb138x_chip *chip = power_supply_get_drvdata(psy);
	unsigned int stat = 0;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		ret = regmap_read(chip->regmap, SMB138X_CHGR_STATUS_1, &stat);
		if (ret)
			return ret;
		switch (stat & SMB138X_CHGR_STEP_MASK) {
		case SMB138X_CHGR_TRICKLE:
		case SMB138X_CHGR_PRECHARGE:
		case SMB138X_CHGR_FAST:
		case SMB138X_CHGR_TAPER:
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
			break;
		case SMB138X_CHGR_TERMINATE:
			val->intval = POWER_SUPPLY_STATUS_FULL;
			break;
		default:
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
			break;
		}
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		ret = regmap_read(chip->regmap, SMB138X_CHGR_STATUS_1, &stat);
		if (ret)
			return ret;
		switch (stat & SMB138X_CHGR_STEP_MASK) {
		case SMB138X_CHGR_TRICKLE:
		case SMB138X_CHGR_PRECHARGE:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
			break;
		case SMB138X_CHGR_FAST:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
			break;
		case SMB138X_CHGR_TAPER:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_STANDARD;
			break;
		default:
			val->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
			break;
		}
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
		ret = regmap_read(chip->regmap, SMB138X_CHGR_STATUS_1, &stat);
		if (ret)
			return ret;
		val->intval = (stat & SMB138X_CHGR_STEP_MASK) <= SMB138X_CHGR_TAPER;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = (chip->subtype == SMB138X_SUBTYPE_SMB1381) ?
			      "SMB1381" : "SMB138x";
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct power_supply_desc smb138x_psy_desc = {
	.name = "smb1381-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = smb138x_props,
	.num_properties = ARRAY_SIZE(smb138x_props),
	.get_property = smb138x_get_property,
};

static int smb138x_probe(struct i2c_client *client)
{
	struct power_supply_config cfg = {};
	struct smb138x_chip *chip;
	unsigned int type = 0, chgr = 0, en = 0, misc = 0;
	int ret;

	chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &client->dev;
	chip->regmap = devm_regmap_init_i2c(client, &smb138x_regmap_config);
	if (IS_ERR(chip->regmap))
		return PTR_ERR(chip->regmap);

	ret = regmap_read(chip->regmap, SMB138X_REVID_PERPH_TYPE, &type);
	if (ret)
		return dev_err_probe(&client->dev, ret, "failed to read REVID type\n");
	if (type != SMB138X_REVID_TYPE_VAL)
		return dev_err_probe(&client->dev, -ENODEV,
				     "unexpected REVID type 0x%02x\n", type);

	regmap_read(chip->regmap, SMB138X_REVID_PERPH_SUBTYPE, &chip->subtype);
	regmap_read(chip->regmap, SMB138X_REVID_DIG_MAJOR, &chip->major);
	regmap_read(chip->regmap, SMB138X_REVID_DIG_MINOR, &chip->minor);
	regmap_read(chip->regmap, SMB138X_CHGR_STATUS_1, &chgr);
	regmap_read(chip->regmap, SMB138X_CHGR_ENABLE_CMD, &en);
	regmap_read(chip->regmap, SMB138X_MISC_STATUS, &misc);

	cfg.drv_data = chip;
	cfg.fwnode = dev_fwnode(&client->dev);
	chip->psy = devm_power_supply_register(&client->dev, &smb138x_psy_desc, &cfg);
	if (IS_ERR(chip->psy))
		return PTR_ERR(chip->psy);

	dev_info(&client->dev, "SMB138x subtype=0x%02x rev=%u.%u chgr_stat=0x%02x en=0x%02x misc=0x%02x\n",
		 chip->subtype, chip->major, chip->minor, chgr, en, misc);
	return 0;
}

static const struct of_device_id smb138x_of_match[] = {
	{ .compatible = "qcom,smb1381" },
	{ .compatible = "qcom,smb138x-parallel-slave" },
	{ }
};
MODULE_DEVICE_TABLE(of, smb138x_of_match);

static struct i2c_driver smb138x_driver = {
	.driver = {
		.name = "qcom-smb138x",
		.of_match_table = smb138x_of_match,
	},
	.probe = smb138x_probe,
};
module_i2c_driver(smb138x_driver);

MODULE_DESCRIPTION("Qualcomm SMB138x parallel charger status driver");
MODULE_LICENSE("GPL");
