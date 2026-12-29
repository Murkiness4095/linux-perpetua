// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2017-18 Linaro Limited

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/reboot-mode.h>
#include <linux/regmap.h>

#define PON_GEN2_PS_HOLD_RST_CTL	0x5a
#define PON_GEN2_PS_HOLD_RST_CTL2	0x5b
#define PON_PS_HOLD_TYPE_MASK		GENMASK(3, 0)
#define PON_PS_HOLD_SHUTDOWN		0x04
#define PON_PS_HOLD_RESET_EN		BIT(7)
#define PON_SOFT_RB_SPARE		0x8f

#define GEN1_REASON_SHIFT		2
#define GEN2_REASON_SHIFT		1

#define NO_REASON_SHIFT			0

struct qcom_pon {
	struct device *dev;
	struct regmap *regmap;
	u32 baseaddr;
	struct reboot_mode_driver reboot_mode;
	long reason_shift;
};

static int qcom_pon_prepare_poweroff(struct sys_off_data *data)
{
	struct qcom_pon *pon = data->cb_data;
	u32 ctl = pon->baseaddr + PON_GEN2_PS_HOLD_RST_CTL;
	u32 enable = pon->baseaddr + PON_GEN2_PS_HOLD_RST_CTL2;
	unsigned int type, config;
	int ret, enable_ret;

	ret = regmap_clear_bits(pon->regmap, enable, PON_PS_HOLD_RESET_EN);
	if (ret)
		goto report;

	/* The PON needs ten sleep-clock cycles with the reset disabled. */
	usleep_range(500, 600);
	ret = regmap_update_bits(pon->regmap, ctl, PON_PS_HOLD_TYPE_MASK,
				 PON_PS_HOLD_SHUTDOWN);
	enable_ret = regmap_set_bits(pon->regmap, enable, PON_PS_HOLD_RESET_EN);
	if (ret || enable_ret) {
		ret = ret ?: enable_ret;
		goto report;
	}

	ret = regmap_read(pon->regmap, ctl, &type);
	if (ret)
		goto report;
	ret = regmap_read(pon->regmap, enable, &config);
	if (ret)
		goto report;
	if ((type & PON_PS_HOLD_TYPE_MASK) != PON_PS_HOLD_SHUTDOWN ||
	    !(config & PON_PS_HOLD_RESET_EN))
		ret = -EIO;

report:
	if (ret)
		dev_err(pon->dev, "failed to prepare PMIC power off: %d\n", ret);

	return NOTIFY_DONE;
}

static int qcom_pon_reboot_mode_write(struct reboot_mode_driver *reboot,
				    unsigned int magic)
{
	struct qcom_pon *pon = container_of
			(reboot, struct qcom_pon, reboot_mode);
	int ret;

	ret = regmap_update_bits(pon->regmap,
				 pon->baseaddr + PON_SOFT_RB_SPARE,
				 GENMASK(7, pon->reason_shift),
				 magic << pon->reason_shift);
	if (ret < 0)
		dev_err(pon->dev, "update reboot mode bits failed\n");

	return ret;
}

static int qcom_pon_probe(struct platform_device *pdev)
{
	struct qcom_pon *pon;
	long reason_shift;
	int error;

	pon = devm_kzalloc(&pdev->dev, sizeof(*pon), GFP_KERNEL);
	if (!pon)
		return -ENOMEM;

	pon->dev = &pdev->dev;

	pon->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!pon->regmap) {
		dev_err(&pdev->dev, "failed to locate regmap\n");
		return -ENODEV;
	}

	error = of_property_read_u32(pdev->dev.of_node, "reg",
				     &pon->baseaddr);
	if (error)
		return error;

	reason_shift = (long)of_device_get_match_data(&pdev->dev);

	if (reason_shift != NO_REASON_SHIFT) {
		pon->reboot_mode.dev = &pdev->dev;
		pon->reason_shift = reason_shift;
		pon->reboot_mode.write = qcom_pon_reboot_mode_write;
		error = devm_reboot_mode_register(&pdev->dev, &pon->reboot_mode);
		if (error) {
			dev_err(&pdev->dev, "can't register reboot mode\n");
			return error;
		}
	}

	if (of_device_is_compatible(pon->dev->of_node, "qcom,pm8998-pon") &&
	    of_property_read_bool(pon->dev->of_node, "system-power-controller")) {
		error = devm_register_sys_off_handler(pon->dev,
						     SYS_OFF_MODE_POWER_OFF_PREPARE,
						     SYS_OFF_PRIO_DEFAULT,
						     qcom_pon_prepare_poweroff, pon);
		if (error)
			return dev_err_probe(pon->dev, error,
					     "failed to register power-off preparation\n");
	}

	platform_set_drvdata(pdev, pon);

	return devm_of_platform_populate(&pdev->dev);
}

static const struct of_device_id qcom_pon_id_table[] = {
	{ .compatible = "qcom,pm8916-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8941-pon", .data = (void *)NO_REASON_SHIFT },
	{ .compatible = "qcom,pms405-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8998-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ .compatible = "qcom,pmk8350-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_pon_id_table);

static struct platform_driver qcom_pon_driver = {
	.probe = qcom_pon_probe,
	.driver = {
		.name = "qcom-pon",
		.of_match_table = qcom_pon_id_table,
	},
};
module_platform_driver(qcom_pon_driver);

MODULE_DESCRIPTION("Qualcomm Power On driver");
MODULE_LICENSE("GPL v2");
