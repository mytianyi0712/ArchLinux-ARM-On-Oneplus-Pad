// SPDX-License-Identifier: GPL-2.0
/*
 * GT9779 VCM (voice coil motor) driver for the OPD2407 main camera.
 *
 * The OnePlus Pad (OPD2407, project 24921 "dunhuang") main module is a
 * Hi-846 with a GT9779 AF actuator at I2C address 0x0c (8-bit 0x18),
 * powered from MT6368 VIBR (2.8 V).  The vendor driver is
 * vendor/oplus/kernel/camera/lens/vcm/v4l2/gt9779_24921/gt9779_24921.c
 * (MTK imgsensor framework); this is the same programming model written
 * against the mainline V4L2 subdev / media controller API.
 *
 * Programming model (from the vendor driver and dw9807-vcm.c):
 *   - 10-bit absolute position, 0..1023
 *   - 16-bit position word written at register 0x03, MSB first
 *   - bring-up: read HW version at 0x00, then 0x02 = 0x02,
 *     0x06 = 0xa1, 0x07 = 0x3b
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>
#include <linux/swab.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>

#define GT9779_NAME		"gt9779"
#define GT9779_MAX_FOCUS_POS	1023
#define GT9779_FOCUS_STEPS	1
#define GT9779_SET_POSITION_ADDR	0x03
#define GT9779_HW_VERSION_ADDR	0x00
#define GT9779_CTRL_DELAY_US	5000

struct gt9779_device {
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_subdev sd;
	struct v4l2_ctrl *focus;
	struct regulator *vin;
	struct regulator *vdd;
};

static inline struct gt9779_device *sd_to_gt9779(struct v4l2_subdev *sd)
{
	return container_of(sd, struct gt9779_device, sd);
}

static int gt9779_set_position(struct gt9779_device *dev, u16 val)
{
	struct i2c_client *client = v4l2_get_subdevdata(&dev->sd);

	/* The DAC word goes MSB first into 0x03/0x04. */
	return i2c_smbus_write_word_data(client, GT9779_SET_POSITION_ADDR,
					 swab16(val));
}

static int gt9779_hw_init(struct gt9779_device *dev)
{
	struct i2c_client *client = v4l2_get_subdevdata(&dev->sd);
	int ret;

	ret = i2c_smbus_read_byte_data(client, GT9779_HW_VERSION_ADDR);
	if (ret < 0) {
		dev_err(&client->dev, "cannot read HW version: %d\n", ret);
		return ret;
	}
	dev_dbg(&client->dev, "HW version 0x%02x\n", ret);

	ret = i2c_smbus_write_byte_data(client, 0x02, 0x02);
	if (ret)
		return ret;
	ret = i2c_smbus_write_byte_data(client, 0x06, 0xa1);
	if (ret)
		return ret;
	ret = i2c_smbus_write_byte_data(client, 0x07, 0x3b);
	if (ret)
		return ret;

	usleep_range(GT9779_CTRL_DELAY_US, GT9779_CTRL_DELAY_US + 1000);

	/* Park at the origin until userspace asks for a position. */
	return gt9779_set_position(dev, 0);
}

static int gt9779_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct gt9779_device *dev = container_of(ctrl->handler,
						 struct gt9779_device, ctrls);

	if (ctrl->id != V4L2_CID_FOCUS_ABSOLUTE)
		return -EINVAL;

	return gt9779_set_position(dev, ctrl->val);
}

static const struct v4l2_ctrl_ops gt9779_ctrl_ops = {
	.s_ctrl = gt9779_set_ctrl,
};

static const struct v4l2_subdev_ops gt9779_sd_ops = { };

static int gt9779_init_controls(struct gt9779_device *dev)
{
	struct v4l2_ctrl_handler *hdl = &dev->ctrls;

	v4l2_ctrl_handler_init(hdl, 1);
	dev->focus = v4l2_ctrl_new_std(hdl, &gt9779_ctrl_ops,
				       V4L2_CID_FOCUS_ABSOLUTE, 0,
				       GT9779_MAX_FOCUS_POS,
				       GT9779_FOCUS_STEPS, 0);
	if (hdl->error)
		return hdl->error;

	dev->sd.ctrl_handler = hdl;
	return 0;
}

static int gt9779_probe(struct i2c_client *client)
{
	struct device *device = &client->dev;
	struct gt9779_device *dev;
	int ret;

	dev = devm_kzalloc(device, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->vin = devm_regulator_get(device, "vin");
	if (IS_ERR(dev->vin))
		return dev_err_probe(device, PTR_ERR(dev->vin),
				     "cannot get vin regulator\n");

	dev->vdd = devm_regulator_get_optional(device, "vdd");
	if (IS_ERR(dev->vdd)) {
		if (PTR_ERR(dev->vdd) != -ENODEV)
			return dev_err_probe(device, PTR_ERR(dev->vdd),
					     "cannot get vdd regulator\n");
		dev->vdd = NULL;
	}

	v4l2_i2c_subdev_init(&dev->sd, client, &gt9779_sd_ops);
	dev->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;

	ret = gt9779_init_controls(dev);
	if (ret)
		goto err_free_handler;

	dev->sd.entity.function = MEDIA_ENT_F_LENS;
	ret = media_entity_pads_init(&dev->sd.entity, 0, NULL);
	if (ret)
		goto err_free_handler;

	ret = regulator_enable(dev->vin);
	if (ret) {
		dev_err(device, "cannot enable vin: %d\n", ret);
		goto err_media;
	}
	if (dev->vdd) {
		ret = regulator_enable(dev->vdd);
		if (ret)
			goto err_vin;
	}

	usleep_range(GT9779_CTRL_DELAY_US, GT9779_CTRL_DELAY_US + 1000);

	ret = gt9779_hw_init(dev);
	if (ret) {
		dev_err(device, "VCM init failed: %d\n", ret);
		goto err_vdd;
	}

	ret = v4l2_async_register_subdev(&dev->sd);
	if (ret)
		goto err_vdd;

	dev_info(device, "GT9779 VCM ready (rel. %s)\n", dev->sd.name);
	return 0;

err_vdd:
	if (dev->vdd)
		regulator_disable(dev->vdd);
err_vin:
	regulator_disable(dev->vin);
err_media:
	media_entity_cleanup(&dev->sd.entity);
err_free_handler:
	v4l2_ctrl_handler_free(&dev->ctrls);
	return ret;
}

static void gt9779_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct gt9779_device *dev = sd_to_gt9779(sd);

	v4l2_async_unregister_subdev(sd);
	if (dev->vdd)
		regulator_disable(dev->vdd);
	regulator_disable(dev->vin);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&dev->ctrls);
}

static const struct i2c_device_id gt9779_id_table[] = {
	{ GT9779_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gt9779_id_table);

static const struct of_device_id gt9779_of_match[] = {
	{ .compatible = "oplus,gt9779" },
	{ .compatible = "oplus,gt9779_24921" },
	{ }
};
MODULE_DEVICE_TABLE(of, gt9779_of_match);

static struct i2c_driver gt9779_i2c_driver = {
	.driver = {
		.name = GT9779_NAME,
		.of_match_table = gt9779_of_match,
	},
	.probe = gt9779_probe,
	.remove = gt9779_remove,
	.id_table = gt9779_id_table,
};

module_i2c_driver(gt9779_i2c_driver);

MODULE_AUTHOR("OpenChamber");
MODULE_DESCRIPTION("GT9779 VCM driver for OPD2407 main camera");
MODULE_LICENSE("GPL");
