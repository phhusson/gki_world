// SPDX-License-Identifier: GPL-2.0-only
/*
 * Halo HL7005/HL7006 switch-mode battery charger driver.
 *
 * The HL7005 is a single-cell switch-mode charger with an I2C interface.
 * Register layout is similar to the TI BQ2415x/FAN5405 family, with an
 * additional SAFETY limit register and MONITOR status register.  The chip
 * has a 32 second host watchdog (TMR_RST) which must be petted while the
 * driver is in host mode, otherwise it resets its control registers and
 * stops charging.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/workqueue.h>

#define HL7005_REG_STATUS		0x00
#define HL7005_REG_CTRL0		0x01
#define HL7005_REG_OREG			0x02
#define HL7005_REG_INFO			0x03
#define HL7005_REG_IBAT			0x04
#define HL7005_REG_CTRL1		0x05
#define HL7005_REG_SAFETY		0x06
#define HL7005_REG_MONITOR		0x10

#define HL7005_STATUS_TMR_RST		BIT(7)
#define HL7005_STATUS_EN_STAT		BIT(6)
#define HL7005_STATUS_STAT_MASK		GENMASK(5, 4)
#define HL7005_STATUS_FAULT_MASK	GENMASK(2, 0)
#define HL7005_STATUS_STAT_READY	0
#define HL7005_STATUS_STAT_CHARGING	1
#define HL7005_STATUS_STAT_DONE		2
#define HL7005_STATUS_STAT_FAULT	3

#define HL7005_CTRL0_IINLIM_MASK	GENMASK(7, 6)
#define HL7005_CTRL0_VLOWV_MASK		GENMASK(5, 4)
#define HL7005_CTRL0_TE			BIT(3)
#define HL7005_CTRL0_CE			BIT(2)
#define HL7005_CTRL0_HZ_MODE		BIT(1)
#define HL7005_CTRL0_OPA_MODE		BIT(0)
#define HL7005_CTRL0_VLOWV_3700MV	3

#define HL7005_OREG_VOREG_MASK		GENMASK(7, 2)
#define HL7005_OREG_OTG_PL		BIT(1)
#define HL7005_OREG_OTG_EN		BIT(0)
#define HL7005_VOREG_BASE_UV		3500000
#define HL7005_VOREG_STEP_UV		20000
#define HL7005_VOREG_MAX_INDEX		47

/*
 * IBAT bit 7 is RESET and reads back set on this part, so update_bits()
 * must clear it explicitly or every IBAT write resets the charger.
 */
#define HL7005_IBAT_RESET		BIT(7)
#define HL7005_IBAT_IOCHARGE_MASK	GENMASK(6, 4)
#define HL7005_IBAT_IOCHARGE_SHIFT	4
#define HL7005_IBAT_ITERM_MASK		GENMASK(2, 0)
#define HL7005_IBAT_ITERM_STEP_UA	50000

#define HL7005_SAFETY_ISAFE_MASK	GENMASK(6, 4)
#define HL7005_SAFETY_VSAFE_MASK	GENMASK(3, 0)
#define HL7005_SAFETY_ISAFE_1450MA	7
#define HL7005_SAFETY_VSAFE_4340MV	7
#define HL7005_SAFETY_ISAFE_UV		1050000

#define HL7005_MONITOR_ITERM_CMP	BIT(7)
#define HL7005_MONITOR_VBAT_CMP		BIT(6)
#define HL7005_MONITOR_LINCHG		BIT(5)
#define HL7005_MONITOR_T_120		BIT(4)
#define HL7005_MONITOR_ICHG		BIT(3)
#define HL7005_MONITOR_IVUSB		BIT(2)
#define HL7005_MONITOR_VUSB_VALID	BIT(1)
#define HL7005_MONITOR_CV		BIT(0)

#define HL7005_WORK_INTERVAL_MS		5000

static const int hl7005_iinlim_ua[] = {
	100000, 500000, 800000, 1800000,
};

static const int hl7005_ichg_ua[] = {
	550000, 650000, 750000, 850000,
	1050000, 1150000, 1350000, 1450000,
};

struct hl7005_charger {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct mutex lock;
	struct delayed_work work;
	int last_status;
	int last_online;
};

static int hl7005_find_index(const int *table, int len, int value)
{
	int i, best = 0;

	for (i = 1; i < len; i++) {
		if (abs(table[i] - value) < abs(table[best] - value))
			best = i;
	}

	return best;
}

static int hl7005_get_state(struct hl7005_charger *chg,
			    unsigned int *status, unsigned int *monitor,
			    unsigned int *ctrl0)
{
	int ret;

	ret = regmap_read(chg->regmap, HL7005_REG_STATUS, status);
	if (ret)
		return ret;
	ret = regmap_read(chg->regmap, HL7005_REG_MONITOR, monitor);
	if (ret)
		return ret;

	return regmap_read(chg->regmap, HL7005_REG_CTRL0, ctrl0);
}

static int hl7005_status_from_state(unsigned int status, unsigned int monitor,
				    unsigned int ctrl0)
{
	u8 stat = FIELD_GET(HL7005_STATUS_STAT_MASK, status);
	bool online = (monitor & HL7005_MONITOR_VUSB_VALID) ||
		      stat == HL7005_STATUS_STAT_CHARGING;

	if (!online || (ctrl0 & HL7005_CTRL0_HZ_MODE))
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (ctrl0 & HL7005_CTRL0_CE)
		return POWER_SUPPLY_STATUS_NOT_CHARGING;

	switch (stat) {
	case HL7005_STATUS_STAT_CHARGING:
		return POWER_SUPPLY_STATUS_CHARGING;
	case HL7005_STATUS_STAT_DONE:
		return POWER_SUPPLY_STATUS_FULL;
	default:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
}

static int hl7005_get_property(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct hl7005_charger *chg = power_supply_get_drvdata(psy);
	unsigned int status, monitor, ctrl0, fault, stat, oreg, ibat;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Halo Microelectronics";
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "hl7005";
		return 0;
	default:
		break;
	}

	mutex_lock(&chg->lock);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		ret = hl7005_get_state(chg, &status, &monitor, &ctrl0);
		if (ret)
			break;
		val->intval = hl7005_status_from_state(status, monitor, ctrl0);
		break;
	case POWER_SUPPLY_PROP_ONLINE:
		ret = hl7005_get_state(chg, &status, &monitor, &ctrl0);
		if (ret)
			break;
		stat = FIELD_GET(HL7005_STATUS_STAT_MASK, status);
		val->intval = (monitor & HL7005_MONITOR_VUSB_VALID) ||
			      stat == HL7005_STATUS_STAT_CHARGING;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		ret = hl7005_get_state(chg, &status, &monitor, &ctrl0);
		if (ret)
			break;
		fault = FIELD_GET(HL7005_STATUS_FAULT_MASK, status);
		switch (fault) {
		case 0:
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
			break;
		case 1:
		case 4:
			val->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
			break;
		case 3:
			val->intval = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
			break;
		case 5:
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
			break;
		case 6:
			val->intval = POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE;
			break;
		case 7:
			val->intval = POWER_SUPPLY_HEALTH_NO_BATTERY;
			break;
		default:
			val->intval = POWER_SUPPLY_HEALTH_UNKNOWN;
			break;
		}
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		ret = hl7005_get_state(chg, &status, &monitor, &ctrl0);
		if (ret)
			break;
		if (hl7005_status_from_state(status, monitor, ctrl0) !=
		    POWER_SUPPLY_STATUS_CHARGING) {
			val->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
		} else if (monitor & HL7005_MONITOR_LINCHG) {
			val->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
		} else if (monitor & HL7005_MONITOR_CV) {
			val->intval = POWER_SUPPLY_CHARGE_TYPE_STANDARD;
		} else {
			val->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
		}
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		ret = regmap_read(chg->regmap, HL7005_REG_CTRL0, &ctrl0);
		if (ret)
			break;
		if (ctrl0 & HL7005_CTRL0_HZ_MODE)
			val->intval = POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE;
		else if (ctrl0 & HL7005_CTRL0_CE)
			val->intval = POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE;
		else
			val->intval = POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		ret = regmap_read(chg->regmap, HL7005_REG_CTRL0, &ctrl0);
		if (ret)
			break;
		val->intval = hl7005_iinlim_ua[FIELD_GET(HL7005_CTRL0_IINLIM_MASK,
							 ctrl0)];
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		ret = regmap_read(chg->regmap, HL7005_REG_OREG, &oreg);
		if (ret)
			break;
		val->intval = HL7005_VOREG_BASE_UV +
			      FIELD_GET(HL7005_OREG_VOREG_MASK, oreg) *
			      HL7005_VOREG_STEP_UV;
		val->intval = min(val->intval, 4440000);
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		ret = regmap_read(chg->regmap, HL7005_REG_IBAT, &ibat);
		if (ret)
			break;
		val->intval = hl7005_ichg_ua[FIELD_GET(HL7005_IBAT_IOCHARGE_MASK,
						       ibat)];
		break;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		ret = regmap_read(chg->regmap, HL7005_REG_IBAT, &ibat);
		if (ret)
			break;
		val->intval = (FIELD_GET(HL7005_IBAT_ITERM_MASK, ibat) + 1) *
			      HL7005_IBAT_ITERM_STEP_UA;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	mutex_unlock(&chg->lock);

	return ret;
}

static int hl7005_set_property(struct power_supply *psy,
			       enum power_supply_property psp,
			       const union power_supply_propval *val)
{
	struct hl7005_charger *chg = power_supply_get_drvdata(psy);
	int idx, ret, uv;

	mutex_lock(&chg->lock);

	switch (psp) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		idx = hl7005_find_index(hl7005_iinlim_ua,
					ARRAY_SIZE(hl7005_iinlim_ua),
					val->intval);
		ret = regmap_update_bits(chg->regmap, HL7005_REG_CTRL0,
					 HL7005_CTRL0_IINLIM_MASK,
					 FIELD_PREP(HL7005_CTRL0_IINLIM_MASK,
						    idx));
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		uv = clamp(val->intval, HL7005_VOREG_BASE_UV,
			   HL7005_VOREG_BASE_UV +
			   HL7005_VOREG_MAX_INDEX * HL7005_VOREG_STEP_UV);
		idx = DIV_ROUND_CLOSEST(uv - HL7005_VOREG_BASE_UV,
					HL7005_VOREG_STEP_UV);
		ret = regmap_update_bits(chg->regmap, HL7005_REG_OREG,
					 HL7005_OREG_VOREG_MASK,
					 FIELD_PREP(HL7005_OREG_VOREG_MASK,
						    idx));
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		idx = hl7005_find_index(hl7005_ichg_ua,
					ARRAY_SIZE(hl7005_ichg_ua),
					val->intval);
		ret = regmap_update_bits(chg->regmap, HL7005_REG_IBAT,
					 HL7005_IBAT_IOCHARGE_MASK |
					 HL7005_IBAT_RESET,
					 FIELD_PREP(HL7005_IBAT_IOCHARGE_MASK,
						    idx));
		break;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		idx = clamp(DIV_ROUND_CLOSEST(val->intval,
					      HL7005_IBAT_ITERM_STEP_UA) - 1,
			    0, 7);
		ret = regmap_update_bits(chg->regmap, HL7005_REG_IBAT,
					 HL7005_IBAT_ITERM_MASK |
					 HL7005_IBAT_RESET, idx);
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		switch (val->intval) {
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO:
			ret = regmap_update_bits(chg->regmap, HL7005_REG_CTRL0,
					HL7005_CTRL0_CE | HL7005_CTRL0_HZ_MODE |
					HL7005_CTRL0_OPA_MODE, 0);
			break;
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE:
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE_AWAKE:
			ret = regmap_update_bits(chg->regmap, HL7005_REG_CTRL0,
					HL7005_CTRL0_CE | HL7005_CTRL0_HZ_MODE |
					HL7005_CTRL0_OPA_MODE,
					HL7005_CTRL0_CE);
			break;
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE:
			/* Hi-Z disconnects VBUS from the system rail while keeping USB D+/D- up. */
			ret = regmap_update_bits(chg->regmap, HL7005_REG_CTRL0,
					HL7005_CTRL0_CE | HL7005_CTRL0_HZ_MODE |
					HL7005_CTRL0_OPA_MODE,
					HL7005_CTRL0_HZ_MODE);
			break;
		default:
			ret = -EINVAL;
			break;
		}
		break;
	default:
		ret = -EINVAL;
		break;
	}

	mutex_unlock(&chg->lock);

	return ret;
}

static int hl7005_property_is_writeable(struct power_supply *psy,
					enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		return 1;
	default:
		return 0;
	}
}

static const enum power_supply_property hl7005_properties[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static const struct power_supply_desc hl7005_desc = {
	.name = "hl7005-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = hl7005_properties,
	.num_properties = ARRAY_SIZE(hl7005_properties),
	.get_property = hl7005_get_property,
	.set_property = hl7005_set_property,
	.property_is_writeable = hl7005_property_is_writeable,
	.charge_behaviours = BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE_AWAKE) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE),
};

static int hl7005_pet_watchdog(struct hl7005_charger *chg)
{
	/*
	 * Writing TMR_RST resets the 32 s host watchdog.  TMR_RST auto-clears,
	 * EN_STAT is kept set so the STAT pin remains enabled.
	 */
	return regmap_write(chg->regmap, HL7005_REG_STATUS,
			    HL7005_STATUS_TMR_RST | HL7005_STATUS_EN_STAT);
}

static void hl7005_periodic_work(struct work_struct *work)
{
	struct hl7005_charger *chg = container_of(work,
						  struct hl7005_charger,
						  work.work);
	unsigned int status, monitor, ctrl0;
	int ret, status_val, online;
	bool changed = false;

	mutex_lock(&chg->lock);
	ret = hl7005_pet_watchdog(chg);
	if (!ret && !hl7005_get_state(chg, &status, &monitor, &ctrl0)) {
		unsigned int stat = FIELD_GET(HL7005_STATUS_STAT_MASK, status);

		online = !(ctrl0 & HL7005_CTRL0_OPA_MODE) &&
			 ((monitor & HL7005_MONITOR_VUSB_VALID) ||
			  stat == HL7005_STATUS_STAT_CHARGING);
		status_val = hl7005_status_from_state(status, monitor, ctrl0);
		if (online != chg->last_online ||
		    status_val != chg->last_status) {
			chg->last_online = online;
			chg->last_status = status_val;
			changed = true;
		}
	}
	mutex_unlock(&chg->lock);

	if (changed)
		power_supply_changed(chg->psy);

	mod_delayed_work(system_wq, &chg->work,
			 msecs_to_jiffies(HL7005_WORK_INTERVAL_MS));
}

static const struct regmap_config hl7005_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = HL7005_REG_MONITOR,
};

static int hl7005_hw_init(struct hl7005_charger *chg)
{
	struct power_supply_battery_info *binfo = NULL;
	int iinlim_ua = 500000, ichg_ua = 550000, vbat_uv = 4340000;
	int iterm_ua = 100000;
	unsigned int ctrl0;
	u8 oreg_idx, ibat_idx, iterm_idx;
	u32 tmp;
	int ret;

	ret = power_supply_get_battery_info(chg->psy, &binfo);
	if (ret) {
		if (ret == -ENOMEM)
			return ret;
		binfo = NULL;
	}

	if (binfo) {
		if (binfo->constant_charge_current_max_ua > 0)
			ichg_ua = binfo->constant_charge_current_max_ua;
		if (binfo->constant_charge_voltage_max_uv > 0)
			vbat_uv = binfo->constant_charge_voltage_max_uv;
		if (binfo->charge_term_current_ua > 0)
			iterm_ua = binfo->charge_term_current_ua;
	}
	if (!device_property_read_u32(chg->dev,
				      "input-current-limit-microamp", &tmp))
		iinlim_ua = tmp;

	/*
	 * SAFETY must be written before any other register after a PMIC/charger
	 * POR.  The second-stage bootloader normally already programmed 0x77
	 * (1450 mA / 4.34 V); in that case the register is locked and this
	 * write is ignored harmlessly.
	 */
	ret = regmap_write(chg->regmap, HL7005_REG_SAFETY,
			    FIELD_PREP(HL7005_SAFETY_ISAFE_MASK,
				       HL7005_SAFETY_ISAFE_1450MA) |
			    FIELD_PREP(HL7005_SAFETY_VSAFE_MASK,
				       HL7005_SAFETY_VSAFE_4340MV));
	if (ret)
		goto out_put;

	mdelay(1);

	iinlim_ua = clamp(iinlim_ua, 100000, 1800000);
	ichg_ua = clamp(ichg_ua, 550000, 1450000);
	vbat_uv = clamp(vbat_uv, 3500000, 4440000);
	iterm_ua = clamp(iterm_ua, 50000, 400000);

	ctrl0 = FIELD_PREP(HL7005_CTRL0_IINLIM_MASK,
			   hl7005_find_index(hl7005_iinlim_ua,
					     ARRAY_SIZE(hl7005_iinlim_ua),
					     iinlim_ua));
	ctrl0 |= FIELD_PREP(HL7005_CTRL0_VLOWV_MASK,
			    HL7005_CTRL0_VLOWV_3700MV);
	ctrl0 |= HL7005_CTRL0_TE;

	ret = regmap_write(chg->regmap, HL7005_REG_CTRL0, ctrl0);
	if (ret)
		goto out_put;

	oreg_idx = DIV_ROUND_CLOSEST(vbat_uv - HL7005_VOREG_BASE_UV,
				     HL7005_VOREG_STEP_UV);
	oreg_idx = min(oreg_idx, HL7005_VOREG_MAX_INDEX);
	ret = regmap_write(chg->regmap, HL7005_REG_OREG,
			   FIELD_PREP(HL7005_OREG_VOREG_MASK, oreg_idx) |
			   HL7005_OREG_OTG_PL);
	if (ret)
		goto out_put;

	ibat_idx = hl7005_find_index(hl7005_ichg_ua,
				     ARRAY_SIZE(hl7005_ichg_ua), ichg_ua);
	iterm_idx = clamp(DIV_ROUND_CLOSEST(iterm_ua,
					    HL7005_IBAT_ITERM_STEP_UA) - 1,
			  0, 7);
	ret = regmap_write(chg->regmap, HL7005_REG_IBAT,
			   FIELD_PREP(HL7005_IBAT_IOCHARGE_MASK, ibat_idx) |
			   FIELD_PREP(HL7005_IBAT_ITERM_MASK, iterm_idx));
	if (ret)
		goto out_put;

	ret = hl7005_pet_watchdog(chg);
	if (ret)
		goto out_put;

	dev_info(chg->dev, "HL7005 initialized: %d mV %d mA in %d mA term %d mA\n",
		 vbat_uv / 1000, hl7005_ichg_ua[ibat_idx] / 1000,
		 hl7005_iinlim_ua[hl7005_find_index(hl7005_iinlim_ua,
						    ARRAY_SIZE(hl7005_iinlim_ua),
						    iinlim_ua)] / 1000,
		 (iterm_idx + 1) * HL7005_IBAT_ITERM_STEP_UA / 1000);

out_put:
	if (binfo)
		power_supply_put_battery_info(chg->psy, binfo);
	return ret;
}

static int hl7005_vbus_enable(struct regulator_dev *rdev)
{
	struct hl7005_charger *chg = rdev_get_drvdata(rdev);
	int ret;

	mutex_lock(&chg->lock);
	ret = regmap_update_bits(chg->regmap, HL7005_REG_OREG,
				 HL7005_OREG_OTG_EN, HL7005_OREG_OTG_EN);
	if (!ret)
		ret = regmap_update_bits(chg->regmap, HL7005_REG_CTRL0,
					 HL7005_CTRL0_OPA_MODE |
					 HL7005_CTRL0_HZ_MODE,
					 HL7005_CTRL0_OPA_MODE);
	if (!ret)
		ret = hl7005_pet_watchdog(chg);
	mutex_unlock(&chg->lock);
	if (!ret)
		dev_info(chg->dev, "HL7005 OTG 5V boost enabled\n");
	return ret;
}

static int hl7005_vbus_disable(struct regulator_dev *rdev)
{
	struct hl7005_charger *chg = rdev_get_drvdata(rdev);
	int ret;

	mutex_lock(&chg->lock);
	ret = regmap_update_bits(chg->regmap, HL7005_REG_CTRL0,
				 HL7005_CTRL0_OPA_MODE, 0);
	if (!ret)
		ret = regmap_update_bits(chg->regmap, HL7005_REG_OREG,
					 HL7005_OREG_OTG_EN, 0);
	mutex_unlock(&chg->lock);
	if (!ret)
		dev_info(chg->dev, "HL7005 OTG 5V boost disabled\n");
	return ret;
}

static int hl7005_vbus_is_enabled(struct regulator_dev *rdev)
{
	struct hl7005_charger *chg = rdev_get_drvdata(rdev);
	unsigned int val;
	int ret;

	mutex_lock(&chg->lock);
	ret = regmap_read(chg->regmap, HL7005_REG_CTRL0, &val);
	mutex_unlock(&chg->lock);
	if (ret)
		return ret;
	return !!(val & HL7005_CTRL0_OPA_MODE);
}

static const struct regulator_ops hl7005_vbus_ops = {
	.enable = hl7005_vbus_enable,
	.disable = hl7005_vbus_disable,
	.is_enabled = hl7005_vbus_is_enabled,
};

static const struct regulator_desc hl7005_vbus_desc = {
	.name = "hl7005-otg-vbus",
	.of_match = of_match_ptr("otg-vbus"),
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &hl7005_vbus_ops,
	.fixed_uV = 5000000,
	.n_voltages = 1,
};

static int hl7005_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct hl7005_charger *chg;
	struct power_supply_config psy_cfg = {};
	struct regulator_config rcfg = {};
	struct regulator_dev *rdev;
	int ret;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;

	chg->dev = dev;
	chg->regmap = devm_regmap_init_i2c(client, &hl7005_regmap_config);
	if (IS_ERR(chg->regmap))
		return dev_err_probe(dev, PTR_ERR(chg->regmap),
				     "failed to allocate regmap\n");

	mutex_init(&chg->lock);
	chg->last_status = -1;
	chg->last_online = -1;

	psy_cfg.drv_data = chg;
	psy_cfg.fwnode = dev_fwnode(dev);

	chg->psy = devm_power_supply_register(dev, &hl7005_desc, &psy_cfg);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy),
				     "failed to register power supply\n");

	ret = hl7005_hw_init(chg);
	if (ret)
		return ret;

	rcfg.dev = dev;
	rcfg.driver_data = chg;
	rcfg.regmap = chg->regmap;
	rdev = devm_regulator_register(dev, &hl7005_vbus_desc, &rcfg);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev),
				     "failed to register OTG VBUS regulator\n");

	ret = devm_delayed_work_autocancel(dev, &chg->work,
					   hl7005_periodic_work);
	if (ret)
		return ret;

	schedule_delayed_work(&chg->work, 0);

	return 0;
}

static const struct i2c_device_id hl7005_id[] = {
	{ "hl7005", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, hl7005_id);

static const struct of_device_id hl7005_of_match[] = {
	{ .compatible = "halo,hl7005" },
	{ }
};
MODULE_DEVICE_TABLE(of, hl7005_of_match);

static struct i2c_driver hl7005_driver = {
	.driver = {
		.name = "hl7005-charger",
		.of_match_table = hl7005_of_match,
	},
	.probe = hl7005_probe,
	.id_table = hl7005_id,
};
module_i2c_driver(hl7005_driver);

MODULE_DESCRIPTION("Halo HL7005/HL7006 switch-mode charger driver");
MODULE_LICENSE("GPL");
