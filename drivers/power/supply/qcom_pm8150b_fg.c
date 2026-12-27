// SPDX-License-Identifier: GPL-2.0-only
/* PM8150B fuel-gauge telemetry, based on the Cepheus qcom_fg driver. */

#include <linux/bitops.h>
#include <linux/interrupt.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>

#define PM8150B_FG_MONOTONIC_SOC	0x009
#define PM8150B_FG_VOLTAGE	0x1a0
#define PM8150B_FG_CURRENT	0x1a2
#define PM8150B_FG_RR_STATUS	0x210
#define PM8150B_FG_BATT_MISSING	BIT(0)
#define PM8150B_FG_RR_TEMP	0x288

#define PM8150B_CHGR_STATUS		0x1006
#define PM8150B_CHGR_STATE_MASK		GENMASK(2, 0)
#define PM8150B_CHGR_TRICKLE		1
#define PM8150B_CHGR_PRE_CHARGE		2
#define PM8150B_CHGR_FULLON		3
#define PM8150B_CHGR_TAPER		4
#define PM8150B_CHGR_TERMINATE		5
#define PM8150B_POWER_PATH_STATUS	0x110b
#define PM8150B_POWER_PATH_INPUT	(BIT(4) | BIT(3))
#define PM8150B_POWER_PATH_VALID	BIT(0)

struct pm8150b_fg {
	struct regmap *regmap;
	u32 base;
};

static int pm8150b_fg_voltage_uv(const u8 *raw)
{
	return div_u64((u64)get_unaligned_le16(raw) * 122070, 1000);
}

static int pm8150b_fg_current_ua(const u8 *raw)
{
	/* The gauge reports negative raw current while charging. */
	return -div_s64((s64)(s16)get_unaligned_le16(raw) * 488281, 1000);
}

static int pm8150b_fg_status(struct pm8150b_fg *fg, int *status)
{
	unsigned int path, phase;
	int ret;

	ret = regmap_read(fg->regmap, PM8150B_POWER_PATH_STATUS, &path);
	if (ret)
		return ret;

	if (!(path & PM8150B_POWER_PATH_INPUT) ||
	    !(path & PM8150B_POWER_PATH_VALID)) {
		*status = POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;
	}

	ret = regmap_read(fg->regmap, PM8150B_CHGR_STATUS, &phase);
	if (ret)
		return ret;

	switch (phase & PM8150B_CHGR_STATE_MASK) {
	case PM8150B_CHGR_TRICKLE:
	case PM8150B_CHGR_PRE_CHARGE:
	case PM8150B_CHGR_FULLON:
	case PM8150B_CHGR_TAPER:
		*status = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case PM8150B_CHGR_TERMINATE:
		*status = POWER_SUPPLY_STATUS_FULL;
		break;
	default:
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	}

	return 0;
}

static int pm8150b_fg_get_property(struct power_supply *psy,
				   enum power_supply_property prop,
				   union power_supply_propval *val)
{
	struct pm8150b_fg *fg = power_supply_get_drvdata(psy);
	unsigned int reg, status;
	size_t len = 2;
	u8 raw[4];
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_PRESENT:
	case POWER_SUPPLY_PROP_TEMP:
		ret = regmap_read(fg->regmap, fg->base + PM8150B_FG_RR_STATUS,
				  &status);
		if (ret)
			return ret;

		if (prop == POWER_SUPPLY_PROP_PRESENT) {
			val->intval = !(status & PM8150B_FG_BATT_MISSING);
			return 0;
		}
		if (status & PM8150B_FG_BATT_MISSING)
			return -ENODATA;

		reg = PM8150B_FG_RR_TEMP;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		reg = PM8150B_FG_MONOTONIC_SOC;
		break;
	case POWER_SUPPLY_PROP_POWER_NOW:
		/* Voltage and current occupy adjacent two-byte registers. */
		len = sizeof(raw);
		fallthrough;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		reg = PM8150B_FG_VOLTAGE;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		return pm8150b_fg_status(fg, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		reg = PM8150B_FG_CURRENT;
		break;
	default:
		return -EINVAL;
	}

	ret = regmap_bulk_read(fg->regmap, fg->base + reg, raw, len);
	if (ret)
		return ret;

	if (prop == POWER_SUPPLY_PROP_CAPACITY) {
		/* The two monotonic SOC registers can differ during an update. */
		val->intval = DIV_ROUND_CLOSEST(min(raw[0], raw[1]) * 100, 255);
	} else if (prop == POWER_SUPPLY_PROP_VOLTAGE_NOW) {
		val->intval = pm8150b_fg_voltage_uv(raw);
	} else if (prop == POWER_SUPPLY_PROP_POWER_NOW) {
		val->intval = div_u64((u64)pm8150b_fg_voltage_uv(raw) *
				      abs(pm8150b_fg_current_ua(raw + 2)), 1000000);
	} else if (prop == POWER_SUPPLY_PROP_TEMP) {
		/* RRADC reports whole degrees; power_supply uses tenths. */
		val->intval = sign_extend32(get_unaligned_le16(raw), 9) * 10;
	} else {
		val->intval = pm8150b_fg_current_ua(raw);
	}

	return 0;
}

static const enum power_supply_property pm8150b_fg_properties[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_TEMP,
};

static const struct power_supply_desc pm8150b_fg_desc = {
	.name = "pm8150b-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pm8150b_fg_properties,
	.num_properties = ARRAY_SIZE(pm8150b_fg_properties),
	.get_property = pm8150b_fg_get_property,
};

static irqreturn_t pm8150b_fg_changed_irq(int irq, void *data)
{
	power_supply_changed(data);
	return IRQ_HANDLED;
}

static int pm8150b_fg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config config = { .fwnode = dev_fwnode(dev) };
	struct power_supply *psy;
	struct pm8150b_fg *fg;
	int irq, ret;

	fg = devm_kzalloc(dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;

	fg->regmap = dev_get_regmap(dev->parent, NULL);
	if (!fg->regmap)
		return -ENODEV;

	ret = of_property_read_u32(dev->of_node, "reg", &fg->base);
	if (ret)
		return dev_err_probe(dev, ret, "missing fuel gauge base\n");

	irq = platform_get_irq_byname(pdev, "soc-delta");
	if (irq < 0)
		return irq;

	config.drv_data = fg;
	psy = devm_power_supply_register(dev, &pm8150b_fg_desc, &config);
	if (IS_ERR(psy))
		return dev_err_probe(dev, PTR_ERR(psy), "cannot register fuel gauge\n");

	ret = devm_request_irq(dev, irq, pm8150b_fg_changed_irq, 0, dev_name(dev), psy);
	if (ret)
		return ret;

	irq = platform_get_irq_byname_optional(pdev, "chg-state-change");
	if (irq == -ENXIO)
		return 0;
	if (irq < 0)
		return irq;

	return devm_request_irq(dev, irq, pm8150b_fg_changed_irq, 0, dev_name(dev), psy);
}

static const struct of_device_id pm8150b_fg_match[] = {
	{ .compatible = "qcom,pm8150b-fg" },
	{ }
};
MODULE_DEVICE_TABLE(of, pm8150b_fg_match);

static struct platform_driver pm8150b_fg_driver = {
	.probe = pm8150b_fg_probe,
	.driver = {
		.name = "qcom-pm8150b-fg",
		.of_match_table = pm8150b_fg_match,
	},
};
module_platform_driver(pm8150b_fg_driver);

MODULE_DESCRIPTION("Qualcomm PM8150B fuel gauge");
MODULE_LICENSE("GPL");
