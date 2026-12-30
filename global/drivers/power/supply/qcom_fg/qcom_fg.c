// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Qualcomm PMI8998 Fuel Gauge (gen3) driver.
 *
 * Reads battery telemetry from FG_BATT_SOC (base + 0x000) and
 * FG_BATT_INFO (base + 0x100) via the parent SPMI PMIC regmap.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>

/* FG_BATT_SOC offsets (relative to base, e.g. 0x4000) */
#define BATT_SOC_REG			0x009

/* FG_BATT_INFO offsets (relative to base + 0x100, e.g. 0x4100) */
#define BATT_INFO_OFF			0x100
#define BATT_INFO_BATT_TEMP_LSB		(BATT_INFO_OFF + 0x50)
#define BATT_INFO_VBATT_LSB		(BATT_INFO_OFF + 0xa0)
#define BATT_INFO_IBATT_LSB		(BATT_INFO_OFF + 0xa2)

/* Scale factors for PMI8998 FG gen3 */
#define VBATT_NUM_UV			122070ULL
#define IBATT_NUM_UA			488281LL
#define BATT_TEMP_MIN_DECIC		(-400)
#define BATT_TEMP_MAX_DECIC		1250

struct qcom_fg_chip {
	struct device *dev;
	struct regmap *regmap;
	u32 base;
	struct power_supply *batt_psy;
	struct power_supply_battery_info *batt_info;
};

static int qcom_fg_get_capacity(struct qcom_fg_chip *chip, int *val)
{
	unsigned int raw;
	int ret;

	ret = regmap_read(chip->regmap, chip->base + BATT_SOC_REG, &raw);
	if (ret)
		return ret;

	*val = DIV_ROUND_CLOSEST(raw * 100, 255);
	return 0;
}

static int qcom_fg_get_voltage(struct qcom_fg_chip *chip, int *val)
{
	u8 buf[2];
	int ret;
	u16 raw;

	ret = regmap_bulk_read(chip->regmap,
			       chip->base + BATT_INFO_VBATT_LSB, buf, 2);
	if (ret)
		return ret;

	raw = buf[0] | (buf[1] << 8);
	*val = (int)div_u64((u64)raw * VBATT_NUM_UV, 1000);
	return 0;
}

static int qcom_fg_get_current(struct qcom_fg_chip *chip, int *val)
{
	u8 buf[2];
	int ret;
	s16 raw;

	ret = regmap_bulk_read(chip->regmap,
			       chip->base + BATT_INFO_IBATT_LSB, buf, 2);
	if (ret)
		return ret;

	/*
	 * PMI8998 FG gen3 reports positive current while discharging and
	 * negative while charging; invert to match the Linux power_supply
	 * convention (positive = charging, negative = discharging).
	 */
	raw = (s16)(buf[0] | (buf[1] << 8));
	*val = -(int)div_s64((s64)raw * IBATT_NUM_UA, 1000);
	return 0;
}

static int qcom_fg_get_temp(struct qcom_fg_chip *chip, int *val)
{
	u8 buf[2];
	int ret;
	u16 raw;

	ret = regmap_bulk_read(chip->regmap,
			       chip->base + BATT_INFO_BATT_TEMP_LSB, buf, 2);
	if (ret)
		return ret;

	/* 0.25 K per LSB, convert to tenths of a degree Celsius */
	raw = buf[0] | (buf[1] << 8);
	*val = ((int)raw * 250 / 1000 - 273) * 10 + ((raw % 4) * 10) / 4;
	return 0;
}

static int qcom_fg_get_property(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct qcom_fg_chip *chip = power_supply_get_drvdata(psy);
	int cur = 0, cap = 0, temp = 0;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		return qcom_fg_get_capacity(chip, &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return qcom_fg_get_voltage(chip, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return qcom_fg_get_current(chip, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		return qcom_fg_get_temp(chip, &val->intval);
	case POWER_SUPPLY_PROP_HEALTH:
		ret = qcom_fg_get_temp(chip, &temp);
		if (ret)
			return ret;
		if (temp < 0)
			val->intval = POWER_SUPPLY_HEALTH_COLD;
		else if (temp > 550)
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (temp >= BATT_TEMP_MIN_DECIC &&
			 temp <= BATT_TEMP_MAX_DECIC)
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		else
			val->intval = POWER_SUPPLY_HEALTH_UNKNOWN;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		ret = qcom_fg_get_current(chip, &cur);
		if (ret)
			return ret;
		if (cur > 20000) {
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		} else if (cur < -20000) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		} else if (!qcom_fg_get_capacity(chip, &cap) && cap >= 100) {
			val->intval = POWER_SUPPLY_STATUS_FULL;
		} else {
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		}
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = chip->batt_info->charge_full_design_uah;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = chip->batt_info->voltage_min_design_uv;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = chip->batt_info->voltage_max_design_uv;
		return 0;
	default:
		return -EINVAL;
	}
}

static enum power_supply_property qcom_fg_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
};

static const struct power_supply_desc qcom_fg_desc = {
	.name		= "qcom-battery",
	.type		= POWER_SUPPLY_TYPE_BATTERY,
	.properties	= qcom_fg_props,
	.num_properties	= ARRAY_SIZE(qcom_fg_props),
	.get_property	= qcom_fg_get_property,
};

static int qcom_fg_probe(struct platform_device *pdev)
{
	struct power_supply_config psy_cfg = {};
	struct qcom_fg_chip *chip;
	int ret;

	chip = devm_kzalloc(&pdev->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &pdev->dev;
	chip->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!chip->regmap)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "failed to get parent regmap\n");

	ret = of_property_read_u32(pdev->dev.of_node, "reg", &chip->base);
	if (ret)
		return ret;

	psy_cfg.drv_data = chip;
	psy_cfg.fwnode = dev_fwnode(&pdev->dev);

	chip->batt_psy = devm_power_supply_register(&pdev->dev,
						    &qcom_fg_desc, &psy_cfg);
	if (IS_ERR(chip->batt_psy))
		return dev_err_probe(&pdev->dev, PTR_ERR(chip->batt_psy),
				     "failed to register battery supply\n");

	ret = power_supply_get_battery_info(chip->batt_psy, &chip->batt_info);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to get battery info\n");

	return 0;
}

static const struct of_device_id qcom_fg_match[] = {
	{ .compatible = "qcom,pmi8998-fg" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_fg_match);

static struct platform_driver qcom_fg_driver = {
	.probe		= qcom_fg_probe,
	.driver		= {
		.name		= "qcom-fg",
		.of_match_table	= qcom_fg_match,
	},
};
module_platform_driver(qcom_fg_driver);

MODULE_DESCRIPTION("Qualcomm PMI8998 Fuel Gauge (gen3) driver");
MODULE_LICENSE("GPL");

