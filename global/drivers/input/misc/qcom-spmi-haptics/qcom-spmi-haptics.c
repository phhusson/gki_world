// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SPMI haptics driver (PMI8998 / qpnp-haptic compatible).
 *
 * Implements standard FF_RUMBLE force-feedback over the SPMI haptics
 * peripheral (SID 3, base 0xc000 on PMI8998).
 */

#include <linux/bitfield.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define HAP_REG_PERPH_TYPE		0x04
#define HAP_REG_PERPH_SUBTYPE		0x05
#define HAP_REG_STATUS1			0x0a
#define HAP_REG_EN_CTL1			0x46
#define HAP_REG_ACTUATOR_CFG		0x4c
#define HAP_REG_LRA_AUTO_RES_CFG	0x4f
#define HAP_REG_PLAY_MODE		0x50
#define HAP_REG_VMAX_CFG		0x51
#define HAP_REG_ILIM_CFG		0x52
#define HAP_REG_SC_DEB_CFG		0x53
#define HAP_REG_RATE_CFG1		0x54
#define HAP_REG_RATE_CFG2		0x55
#define HAP_REG_INT_PWM_FREQ_SEL	0x56
#define HAP_REG_WAVE_SHAPE		0x5b
#define HAP_REG_BRAKE_PATTERN		0x5c
#define HAP_REG_PLAY			0x70

#define HAP_EN_BIT			BIT(7)
#define HAP_PLAY_BIT			BIT(7)

#define HAP_ACTUATOR_LRA		0x00
#define HAP_ACTUATOR_ERM		0x01

#define HAP_PLAY_MODE_DIRECT		0x00

#define HAP_VMAX_MIN_MV			116
#define HAP_VMAX_MAX_MV			3596
#define HAP_VMAX_MASK			GENMASK(5, 1)

#define HAP_ILIM_800MA			0x01
#define HAP_SC_DEB_8CYCLES		0x02
#define HAP_RATE_STEP_US		5

#define HAP_DEFAULT_VMAX_MV		3200
#define HAP_DEFAULT_PLAY_RATE_US	5000

struct spmi_haptics {
	struct device *dev;
	struct regmap *regmap;
	struct input_dev *input;
	struct work_struct work;
	u32 base;
	u32 vmax_mv;
	u32 play_rate_us;
	u32 magnitude;
	bool active;
};

static int spmi_haptics_write_vmax(struct spmi_haptics *hap, u32 mv)
{
	u32 val;

	if (mv > HAP_VMAX_MAX_MV)
		mv = HAP_VMAX_MAX_MV;
	if (mv < HAP_VMAX_MIN_MV)
		mv = HAP_VMAX_MIN_MV;

	val = FIELD_PREP(HAP_VMAX_MASK, DIV_ROUND_CLOSEST(mv, HAP_VMAX_MIN_MV));
	return regmap_write(hap->regmap, hap->base + HAP_REG_VMAX_CFG, val);
}

static void spmi_haptics_work(struct work_struct *work)
{
	struct spmi_haptics *hap = container_of(work, struct spmi_haptics, work);
	int ret;

	if (hap->active && hap->magnitude) {
		u32 mv = (u64)hap->vmax_mv * hap->magnitude / 0xffff;

		if (mv < HAP_VMAX_MIN_MV)
			mv = HAP_VMAX_MIN_MV;

		ret = spmi_haptics_write_vmax(hap, mv);
		if (ret)
			dev_err(hap->dev, "failed to write vmax: %d\n", ret);

		ret = regmap_write(hap->regmap, hap->base + HAP_REG_EN_CTL1,
				   HAP_EN_BIT);
		if (ret)
			dev_err(hap->dev, "failed to enable haptics: %d\n", ret);

		ret = regmap_write(hap->regmap, hap->base + HAP_REG_PLAY,
				   HAP_PLAY_BIT);
		if (ret)
			dev_err(hap->dev, "failed to start play: %d\n", ret);
	} else {
		regmap_write(hap->regmap, hap->base + HAP_REG_PLAY, 0);
		regmap_write(hap->regmap, hap->base + HAP_REG_EN_CTL1, 0);
	}
}

static int spmi_haptics_play(struct input_dev *input, void *data,
			     struct ff_effect *effect)
{
	struct spmi_haptics *hap = input_get_drvdata(input);
	u32 mag;

	mag = effect->u.rumble.strong_magnitude;
	if (!mag)
		mag = effect->u.rumble.weak_magnitude;

	hap->magnitude = mag;
	hap->active = !!mag;
	schedule_work(&hap->work);

	return 0;
}

static void spmi_haptics_close(struct input_dev *input)
{
	struct spmi_haptics *hap = input_get_drvdata(input);

	hap->active = false;
	hap->magnitude = 0;
	cancel_work_sync(&hap->work);
	regmap_write(hap->regmap, hap->base + HAP_REG_PLAY, 0);
	regmap_write(hap->regmap, hap->base + HAP_REG_EN_CTL1, 0);
}

static int spmi_haptics_hw_init(struct spmi_haptics *hap)
{
	unsigned int type = 0, subtype = 0;
	u16 rate_val;
	int ret;

	ret = regmap_read(hap->regmap, hap->base + HAP_REG_PERPH_TYPE, &type);
	if (ret)
		return ret;
	ret = regmap_read(hap->regmap, hap->base + HAP_REG_PERPH_SUBTYPE, &subtype);
	if (ret)
		return ret;

	dev_info(hap->dev, "PMI haptics type=0x%02x subtype=0x%02x (base=0x%x)\n",
		 type, subtype, hap->base);

	ret = regmap_write(hap->regmap, hap->base + HAP_REG_PLAY, 0);
	if (ret)
		return ret;
	ret = regmap_write(hap->regmap, hap->base + HAP_REG_EN_CTL1, 0);
	if (ret)
		return ret;

	/* Configure LRA direct play mode with safe current/debounce limits. */
	ret = regmap_write(hap->regmap, hap->base + HAP_REG_ACTUATOR_CFG,
			   HAP_ACTUATOR_LRA);
	if (ret)
		return ret;
	ret = regmap_write(hap->regmap, hap->base + HAP_REG_PLAY_MODE,
			   HAP_PLAY_MODE_DIRECT);
	if (ret)
		return ret;
	ret = regmap_write(hap->regmap, hap->base + HAP_REG_ILIM_CFG,
			   HAP_ILIM_800MA);
	if (ret)
		return ret;
	ret = regmap_write(hap->regmap, hap->base + HAP_REG_SC_DEB_CFG,
			   HAP_SC_DEB_8CYCLES);
	if (ret)
		return ret;

	rate_val = clamp_val(hap->play_rate_us / HAP_RATE_STEP_US, 1, 0xfff);
	ret = regmap_write(hap->regmap, hap->base + HAP_REG_RATE_CFG1,
			   rate_val & 0xff);
	if (ret)
		return ret;
	ret = regmap_write(hap->regmap, hap->base + HAP_REG_RATE_CFG2,
			   (rate_val >> 8) & 0x0f);
	if (ret)
		return ret;

	return spmi_haptics_write_vmax(hap, hap->vmax_mv);
}

static int spmi_haptics_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct spmi_haptics *hap;
	int ret;

	hap = devm_kzalloc(dev, sizeof(*hap), GFP_KERNEL);
	if (!hap)
		return -ENOMEM;

	hap->dev = dev;
	INIT_WORK(&hap->work, spmi_haptics_work);

	hap->regmap = dev_get_regmap(dev->parent, NULL);
	if (!hap->regmap)
		return dev_err_probe(dev, -ENODEV, "failed to get parent regmap\n");

	ret = device_property_read_u32(dev, "reg", &hap->base);
	if (ret)
		return dev_err_probe(dev, ret, "missing reg property\n");

	hap->vmax_mv = HAP_DEFAULT_VMAX_MV;
	device_property_read_u32(dev, "qcom,vmax-mv", &hap->vmax_mv);

	hap->play_rate_us = HAP_DEFAULT_PLAY_RATE_US;
	device_property_read_u32(dev, "qcom,wave-play-rate-us", &hap->play_rate_us);

	ret = spmi_haptics_hw_init(hap);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize haptics\n");

	hap->input = devm_input_allocate_device(dev);
	if (!hap->input)
		return -ENOMEM;

	hap->input->name = "qcom-spmi-haptics";
	hap->input->id.bustype = BUS_HOST;
	hap->input->close = spmi_haptics_close;
	input_set_drvdata(hap->input, hap);
	input_set_capability(hap->input, EV_FF, FF_RUMBLE);

	ret = input_ff_create_memless(hap->input, NULL, spmi_haptics_play);
	if (ret)
		return dev_err_probe(dev, ret, "failed to create ff device\n");

	ret = input_register_device(hap->input);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register input device\n");

	platform_set_drvdata(pdev, hap);
	return 0;
}

static void spmi_haptics_remove(struct platform_device *pdev)
{
	struct spmi_haptics *hap = platform_get_drvdata(pdev);

	cancel_work_sync(&hap->work);
	regmap_write(hap->regmap, hap->base + HAP_REG_PLAY, 0);
	regmap_write(hap->regmap, hap->base + HAP_REG_EN_CTL1, 0);
}

static const struct of_device_id spmi_haptics_of_match[] = {
	{ .compatible = "qcom,spmi-haptics" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, spmi_haptics_of_match);

static struct platform_driver spmi_haptics_driver = {
	.driver = {
		.name = "qcom-spmi-haptics",
		.of_match_table = spmi_haptics_of_match,
	},
	.probe = spmi_haptics_probe,
	.remove = spmi_haptics_remove,
};
module_platform_driver(spmi_haptics_driver);

MODULE_DESCRIPTION("Qualcomm SPMI haptics driver");
MODULE_LICENSE("GPL");
