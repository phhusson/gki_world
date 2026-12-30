// SPDX-License-Identifier: GPL-2.0-only
/*
 * ON Semiconductor LC898217XC voice coil motor (VCM) lens driver.
 *
 * Parameters extracted from F(x)tec Pro1 (QX1000) vendor
 * libactuator_lc898217xc.so (0x72 7-bit I2C, init reg 0xe0=0x01,
 * 16-bit big-endian target position reg 0x84).
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>

#define LC898217XC_REG_INIT		0xe0
#define LC898217XC_REG_POSITION		0x84

#define LC898217XC_MAX_FOCUS_POS	1023
#define LC898217XC_FOCUS_STEPS		1

static const char * const lc898217xc_supply_names[] = {
	"vdd",
	"vio",
};

struct lc898217xc {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *focus;
	struct regulator_bulk_data supplies[ARRAY_SIZE(lc898217xc_supply_names)];
	struct i2c_client *client;
};

static inline struct lc898217xc *sd_to_lc898217xc(struct v4l2_subdev *sd)
{
	return container_of(sd, struct lc898217xc, sd);
}

static int lc898217xc_write_u8(struct i2c_client *client, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	int ret;

	ret = i2c_master_send(client, buf, sizeof(buf));
	if (ret != sizeof(buf))
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int lc898217xc_write_u16(struct i2c_client *client, u8 reg, u16 val)
{
	u8 buf[3] = { reg, val >> 8, val & 0xff };
	int ret;

	ret = i2c_master_send(client, buf, sizeof(buf));
	if (ret != sizeof(buf))
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int lc898217xc_read_u8(struct i2c_client *client, u8 reg, u8 *val)
{
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int lc898217xc_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct lc898217xc *vcm = sd_to_lc898217xc(sd);
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(vcm->supplies), vcm->supplies);
	if (ret)
		return ret;

	usleep_range(5000, 10000);

	ret = lc898217xc_write_u8(vcm->client, LC898217XC_REG_INIT, 0x01);
	if (ret) {
		regulator_bulk_disable(ARRAY_SIZE(vcm->supplies), vcm->supplies);
		return ret;
	}

	usleep_range(1000, 2000);
	return 0;
}

static int lc898217xc_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct lc898217xc *vcm = sd_to_lc898217xc(sd);

	regulator_bulk_disable(ARRAY_SIZE(vcm->supplies), vcm->supplies);
	return 0;
}

static int lc898217xc_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct lc898217xc *vcm = container_of(ctrl->handler,
					      struct lc898217xc, ctrls);

	if (ctrl->id != V4L2_CID_FOCUS_ABSOLUTE)
		return -EINVAL;

	if (!pm_runtime_get_if_in_use(&vcm->client->dev))
		return 0;

	lc898217xc_write_u16(vcm->client, LC898217XC_REG_POSITION, ctrl->val);
	pm_runtime_put(&vcm->client->dev);

	return 0;
}

static const struct v4l2_ctrl_ops lc898217xc_ctrl_ops = {
	.s_ctrl = lc898217xc_s_ctrl,
};

static int lc898217xc_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	return pm_runtime_resume_and_get(sd->dev);
}

static int lc898217xc_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	pm_runtime_put(sd->dev);
	return 0;
}

static const struct v4l2_subdev_internal_ops lc898217xc_internal_ops = {
	.open = lc898217xc_open,
	.close = lc898217xc_close,
};

static const struct v4l2_subdev_ops lc898217xc_ops = { };

static int lc898217xc_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct lc898217xc *vcm;
	unsigned int i;
	u8 init_status = 0;
	int ret;

	vcm = devm_kzalloc(dev, sizeof(*vcm), GFP_KERNEL);
	if (!vcm)
		return -ENOMEM;

	vcm->client = client;
	for (i = 0; i < ARRAY_SIZE(lc898217xc_supply_names); i++)
		vcm->supplies[i].supply = lc898217xc_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(vcm->supplies),
				      vcm->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	v4l2_i2c_subdev_init(&vcm->sd, client, &lc898217xc_ops);
	vcm->sd.internal_ops = &lc898217xc_internal_ops;
	vcm->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	vcm->sd.entity.function = MEDIA_ENT_F_LENS;

	v4l2_ctrl_handler_init(&vcm->ctrls, 1);
	vcm->focus = v4l2_ctrl_new_std(&vcm->ctrls, &lc898217xc_ctrl_ops,
				       V4L2_CID_FOCUS_ABSOLUTE,
				       0, LC898217XC_MAX_FOCUS_POS,
				       LC898217XC_FOCUS_STEPS, 0);
	if (vcm->ctrls.error) {
		ret = vcm->ctrls.error;
		goto err_ctrls;
	}
	vcm->sd.ctrl_handler = &vcm->ctrls;

	ret = media_entity_pads_init(&vcm->sd.entity, 0, NULL);
	if (ret)
		goto err_ctrls;

	ret = lc898217xc_power_on(dev);
	if (ret) {
		dev_err(dev, "LC898217XC probe/init failed: %d\n", ret);
		goto err_entity;
	}

	if (lc898217xc_read_u8(client, LC898217XC_REG_INIT, &init_status) == 0)
		dev_info(dev, "detected ONSemi LC898217XC (init reg 0xe0=0x%02x)\n",
			 init_status);
	else
		dev_info(dev, "detected ONSemi LC898217XC\n");

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	ret = v4l2_async_register_subdev(&vcm->sd);
	if (ret)
		goto err_pm;

	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	lc898217xc_power_off(dev);
err_entity:
	media_entity_cleanup(&vcm->sd.entity);
err_ctrls:
	v4l2_ctrl_handler_free(&vcm->ctrls);
	return ret;
}

static void lc898217xc_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct lc898217xc *vcm = sd_to_lc898217xc(sd);

	v4l2_async_unregister_subdev(&vcm->sd);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		lc898217xc_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	media_entity_cleanup(&vcm->sd.entity);
	v4l2_ctrl_handler_free(&vcm->ctrls);
}

static const struct dev_pm_ops lc898217xc_pm_ops = {
	SET_RUNTIME_PM_OPS(lc898217xc_power_off, lc898217xc_power_on, NULL)
};

static const struct of_device_id lc898217xc_of_match[] = {
	{ .compatible = "onnn,lc898217xc" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, lc898217xc_of_match);

static struct i2c_driver lc898217xc_i2c_driver = {
	.driver = {
		.name = "lc898217xc",
		.of_match_table = lc898217xc_of_match,
		.pm = &lc898217xc_pm_ops,
	},
	.probe = lc898217xc_probe,
	.remove = lc898217xc_remove,
};
module_i2c_driver(lc898217xc_i2c_driver);

MODULE_DESCRIPTION("ON Semiconductor LC898217XC VCM lens driver");
MODULE_LICENSE("GPL");
