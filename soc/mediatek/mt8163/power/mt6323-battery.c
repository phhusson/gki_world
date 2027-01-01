// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6323 PMIC AUXADC battery voltage and capacity driver.
 *
 * Samples VBAT via MT6323 PMIC AUXADC channel 0 (BATADC, 15-bit, 4x divider,
 * 1.8 V reference -> ~0.22 mV/LSB), derives state-of-charge from a
 * "simple-battery" OCV lookup table, and pulls charging status / current /
 * NTC temperature from the board's primary charger supply (e.g. bq25890).
 */

#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/kernel.h>
#include <linux/mfd/mt6323/registers.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define MT6323_AUXADC_VBAT_EN_BIT	BIT(4) /* AUXADC_CON11[4] */
/*
 * Stock Z301M read_adc_v_bat_sense() samples MT6323 AUXADC channel 6
 * (AUXADC_CON22 bit 6 -> AUXADC_ADC1 @ 0x0716, 15-bit, 4x divider, 1.8 V ref).
 */
#define MT6323_AUXADC_VBAT_REG		MT6323_AUXADC_ADC1
#define MT6323_AUXADC_RQST_VBAT		BIT(6) /* AUXADC_CON22[6] */
#define MT6323_AUXADC_RDY		BIT(15)
#define MT6323_AUXADC_DATA_MASK		GENMASK(14, 0)
#define MT6323_VBAT_REF_MV		1800ULL
#define MT6323_VBAT_RATIO		4ULL
#define MT6323_VBAT_SAMPLES		4
#define MT6323_VBAT_POLL_US		1000
#define MT6323_VBAT_TIMEOUT_US		50000

#define MT6323_BATTERY_POLL_MS		30000
#define MT6323_BATTERY_DEFAULT_TEMP_DC	250 /* 25.0 C in tenths of degC */

struct mt6323_battery {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct mutex lock;
	struct delayed_work work;
	int last_capacity;
	int last_status;
};

static struct regmap *mt6323_battery_get_pmic(struct device *dev)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct mt6397_chip *chip;
	struct regmap *regmap;

	if (dev->parent) {
		regmap = dev_get_regmap(dev->parent, NULL);
		if (regmap)
			return regmap;
	}

	np = of_parse_phandle(dev->of_node, "mediatek,pmic", 0);
	if (!np)
		np = of_find_compatible_node(NULL, NULL, "mediatek,mt6323");
	if (!np)
		return ERR_PTR(-ENODEV);

	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);

	chip = platform_get_drvdata(pdev);
	regmap = chip ? chip->regmap : NULL;
	put_device(&pdev->dev);

	return regmap ? regmap : ERR_PTR(-EPROBE_DEFER);
}

static int mt6323_battery_read_auxadc_uv(struct mt6323_battery *bat, int *uv)
{
	u64 sum = 0;
	u32 val;
	int i, ret;

	mutex_lock(&bat->lock);

	ret = regmap_update_bits(bat->regmap, MT6323_AUXADC_CON11,
				 MT6323_AUXADC_VBAT_EN_BIT,
				 MT6323_AUXADC_VBAT_EN_BIT);
	if (ret)
		goto out_unlock;

	for (i = 0; i < MT6323_VBAT_SAMPLES; i++) {
		ret = regmap_update_bits(bat->regmap, MT6323_AUXADC_CON22,
					 MT6323_AUXADC_RQST_VBAT, 0);
		if (ret)
			goto out_unlock;

		ret = regmap_update_bits(bat->regmap, MT6323_AUXADC_CON22,
					 MT6323_AUXADC_RQST_VBAT,
					 MT6323_AUXADC_RQST_VBAT);
		if (ret)
			goto out_unlock;

		usleep_range(1000, 1500);
		ret = regmap_read_poll_timeout(bat->regmap,
					       MT6323_AUXADC_VBAT_REG,
					       val, val & MT6323_AUXADC_RDY,
					       MT6323_VBAT_POLL_US,
					       MT6323_VBAT_TIMEOUT_US);
		if (ret)
			goto out_unlock;

		sum += val & MT6323_AUXADC_DATA_MASK;
	}

	*uv = (int)(div_u64(sum * MT6323_VBAT_RATIO * MT6323_VBAT_REF_MV * 1000ULL,
			    (u64)MT6323_VBAT_SAMPLES * 32768ULL));

out_unlock:
	mutex_unlock(&bat->lock);
	return ret;
}

static struct power_supply *mt6323_battery_get_charger(struct mt6323_battery *bat)
{
	struct power_supply *psy;

	psy = power_supply_get_by_reference(dev_fwnode(bat->dev),
					    "power-supplies");
	return IS_ERR(psy) ? NULL : psy;
}

static int mt6323_battery_read_uv(struct mt6323_battery *bat, int *uv)
{
	int ret = mt6323_battery_read_auxadc_uv(bat, uv);

	if (!ret && *uv >= 2500000 && *uv <= 5000000)
		return 0;

	/* Fallback to charger ADC if PMIC AUXADC read fails or is out of range */
	{
		struct power_supply *chg = mt6323_battery_get_charger(bat);
		union power_supply_propval prop;

		if (chg) {
			ret = power_supply_get_property(chg,
							POWER_SUPPLY_PROP_VOLTAGE_NOW,
							&prop);
			power_supply_put(chg);
			if (!ret && prop.intval > 0) {
				*uv = prop.intval;
				return 0;
			}
		}
	}

	return ret ? ret : -EIO;
}

static void mt6323_battery_get_charger_info(struct mt6323_battery *bat,
					    int *status, int *online,
					    int *current_ua, int *temp_dc)
{
	struct power_supply *chg;
	union power_supply_propval prop;

	*status = POWER_SUPPLY_STATUS_DISCHARGING;
	*online = 0;
	*current_ua = 0;
	*temp_dc = MT6323_BATTERY_DEFAULT_TEMP_DC;

	chg = mt6323_battery_get_charger(bat);
	if (!chg)
		return;

	if (!power_supply_get_property(chg, POWER_SUPPLY_PROP_ONLINE, &prop))
		*online = prop.intval;

	if (*online &&
	    !power_supply_get_property(chg, POWER_SUPPLY_PROP_STATUS, &prop)) {
		switch (prop.intval) {
		case POWER_SUPPLY_STATUS_CHARGING:
		case POWER_SUPPLY_STATUS_FULL:
		case POWER_SUPPLY_STATUS_NOT_CHARGING:
			*status = prop.intval;
			break;
		default:
			*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
			break;
		}
	}

	if (!power_supply_get_property(chg, POWER_SUPPLY_PROP_CURRENT_NOW, &prop))
		*current_ua = prop.intval;

	if (!power_supply_get_property(chg, POWER_SUPPLY_PROP_TEMP, &prop))
		*temp_dc = prop.intval;

	power_supply_put(chg);
}

static int mt6323_battery_capacity(struct power_supply *psy,
				   struct mt6323_battery *bat, int *capacity)
{
	struct power_supply_battery_info *info = psy->battery_info;
	int status, online, current_ua, temp_dc, uv, cap;
	int ret;

	ret = mt6323_battery_read_uv(bat, &uv);
	if (ret)
		return ret;

	mt6323_battery_get_charger_info(bat, &status, &online, &current_ua,
					&temp_dc);
	if (online && status == POWER_SUPPLY_STATUS_FULL) {
		*capacity = 100;
		return 0;
	}

	if (info && info->ocv_table[0]) {
		cap = power_supply_batinfo_ocv2cap(info, uv, temp_dc / 10);
		if (cap >= 0) {
			*capacity = clamp(cap, 0, 100);
			return 0;
		}
	}

	*capacity = clamp((uv - 3400000) * 100 / (4350000 - 3400000), 0, 100);
	return 0;
}

static int mt6323_battery_get_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       union power_supply_propval *val)
{
	struct mt6323_battery *bat = power_supply_get_drvdata(psy);
	struct power_supply_battery_info *info = psy->battery_info;
	int status, online, current_ua, temp_dc, cap;
	int ret = 0;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		mt6323_battery_get_charger_info(bat, &status, &online,
						&current_ua, &temp_dc);
		val->intval = status;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = mt6323_battery_read_uv(bat, &val->intval);
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		mt6323_battery_get_charger_info(bat, &status, &online,
						&current_ua, &temp_dc);
		val->intval = current_ua;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		mt6323_battery_get_charger_info(bat, &status, &online,
						&current_ua, &temp_dc);
		val->intval = temp_dc;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		ret = mt6323_battery_capacity(psy, bat, &val->intval);
		break;
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		ret = mt6323_battery_capacity(psy, bat, &cap);
		if (ret)
			break;
		if (cap <= 5)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
		else if (cap <= 20)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_LOW;
		else if (cap <= 70)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
		else if (cap < 100)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_HIGH;
		else
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_FULL;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		if (info && info->voltage_min_design_uv > 0)
			val->intval = info->voltage_min_design_uv;
		else
			val->intval = 3400000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		if (info && info->voltage_max_design_uv > 0)
			val->intval = info->voltage_max_design_uv;
		else
			val->intval = 4350000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		if (info && info->charge_full_design_uah > 0)
			val->intval = info->charge_full_design_uah;
		else
			ret = -ENODATA;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static void mt6323_battery_work(struct work_struct *work)
{
	struct mt6323_battery *bat = container_of(to_delayed_work(work),
						  struct mt6323_battery,
						  work);
	int status, online, current_ua, temp_dc, capacity;
	bool changed = false;

	mt6323_battery_get_charger_info(bat, &status, &online, &current_ua,
					&temp_dc);
	if (!mt6323_battery_capacity(bat->psy, bat, &capacity)) {
		if (status != bat->last_status ||
		    capacity != bat->last_capacity) {
			bat->last_status = status;
			bat->last_capacity = capacity;
			changed = true;
		}
	}

	if (changed)
		power_supply_changed(bat->psy);

	mod_delayed_work(system_wq, &bat->work,
			 msecs_to_jiffies(MT6323_BATTERY_POLL_MS));
}

static const enum power_supply_property mt6323_battery_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
};

static void mt6323_battery_external_power_changed(struct power_supply *psy)
{
	struct mt6323_battery *bat = power_supply_get_drvdata(psy);

	mod_delayed_work(system_wq, &bat->work, 0);
}

static const struct power_supply_desc mt6323_battery_desc = {
	.name = "mt6323-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = mt6323_battery_props,
	.num_properties = ARRAY_SIZE(mt6323_battery_props),
	.get_property = mt6323_battery_get_property,
	.external_power_changed = mt6323_battery_external_power_changed,
};

static int mt6323_battery_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6323_battery *bat;
	struct power_supply_config psy_cfg = {};
	struct regmap *regmap;
	int ret;

	regmap = mt6323_battery_get_pmic(dev);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap),
				     "failed to get MT6323 PMIC regmap\n");

	bat = devm_kzalloc(dev, sizeof(*bat), GFP_KERNEL);
	if (!bat)
		return -ENOMEM;

	bat->dev = dev;
	bat->regmap = regmap;

	mutex_init(&bat->lock);
	bat->last_capacity = -1;
	bat->last_status = -1;

	psy_cfg.drv_data = bat;
	psy_cfg.fwnode = dev_fwnode(dev);

	bat->psy = devm_power_supply_register(dev, &mt6323_battery_desc,
					      &psy_cfg);
	if (IS_ERR(bat->psy))
		return dev_err_probe(dev, PTR_ERR(bat->psy),
				     "failed to register MT6323 battery\n");

	ret = devm_delayed_work_autocancel(dev, &bat->work,
					   mt6323_battery_work);
	if (ret)
		return ret;

	schedule_delayed_work(&bat->work, 0);

	dev_info(dev, "MT6323 AUXADC battery monitor registered\n");
	return 0;
}

static const struct of_device_id mt6323_battery_of_match[] = {
	{ .compatible = "mediatek,mt6323-battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6323_battery_of_match);

static struct platform_driver mt6323_battery_driver = {
	.driver = {
		.name = "mt6323-battery",
		.of_match_table = mt6323_battery_of_match,
	},
	.probe = mt6323_battery_probe,
};
module_platform_driver(mt6323_battery_driver);

MODULE_DESCRIPTION("MediaTek MT6323 PMIC AUXADC battery monitor");
MODULE_LICENSE("GPL");
