// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024, Danila Tikhonov <danila@jiaxyga.com>
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/fp_illumination.h>
#include <linux/gpio/consumer.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/sysfs.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

/* Manufacturer Command Set */
#define MCS_ACCESS_PROT_OFF	0xb0
#define MCS_UNKNOWN_B7		0xb7
#define MCS_BIAS_CURRENT_CTRL	0xd1
#define MCS_PASSWD1		0xf0
#define MCS_PASSWD2		0xfc
#define MCS_UNKNOWN_FF		0xff

struct ea8076 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
	struct ea8076_fp *fp;

	/* 亮度合并：拖动时只发最后一次，避免刷屏太快打断面板扫描 */
	struct delayed_work bl_work;
	u16 bl_pending;
	u16 bl_current;
	bool bl_queued;
};

#include "panel-samsung-ea8076-fp.h"

static inline struct ea8076 *to_ea8076(struct drm_panel *panel)
{
	return container_of(panel, struct ea8076, panel);
}

static void ea8076_reset(struct ea8076 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static int ea8076_on(struct ea8076 *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x0c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x2f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x01, 0x4b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2b, 0x00, 0x00, 0x09, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe9, 0x11, 0x55, 0xa6, 0x75, 0xa3, 0xa6, 0x37, 0xbe, 0x00, 0x1a, 0xb8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd9, 0x14, 0x00, 0x00, 0x8f, 0x6e, 0x00, 0x00, 0x8f, 0x2e, 0x6e, 0x34);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x31, 0x01, 0x03, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x50, 0x00, 0x00, 0x40, 0x3d, 0x00, 0x5e, 0x00, 0x00, 0x00, 0x20, 0x07, 0x20, 0x30, 0x58, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe0, 0x0b, 0x75, 0xd8, 0x00, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x00, 0x00, 0xf6, 0x97, 0x0f, 0x6d, 0xe6, 0xcd, 0x05, 0x21, 0x8b, 0xec, 0xed, 0xed, 0xed, 0x0d, 0x3f, 0x60, 0x00, 0x67, 0xfd, 0x6d, 0x51, 0xbc, 0xdd, 0xdd, 0x00, 0x00, 0x07, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0x2f, 0x00, 0x00, 0x03, 0x2e, 0x3c, 0x20, 0xe0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x8c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x31);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x00, 0x00, 0x02, 0x02, 0x42, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x0c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe1, 0x19);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x24);  /* BCTRL + dimming speed 4 */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x55, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 67);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29, 0x00);

	return dsi_ctx.accum_err;
}
static void ea8076_off(struct ea8076 *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x28, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 120);

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
}
static int ea8076_prepare(struct drm_panel *panel)
{
	struct ea8076 *ctx = to_ea8076(panel);
	int ret;

	mutex_lock(&ctx->fp->lock);
	ea8076_fp_panel_off_locked(ctx->fp);
	ea8076_reset(ctx);
	ret = ea8076_on(ctx);
	if (ret < 0)
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	mutex_unlock(&ctx->fp->lock);

	return ret;
}

static int ea8076_unprepare(struct drm_panel *panel)
{
	struct ea8076 *ctx = to_ea8076(panel);

	mutex_lock(&ctx->fp->lock);
	ea8076_fp_off_locked(ctx->fp);
	ea8076_off(ctx);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	ea8076_fp_panel_off_locked(ctx->fp);
	mutex_unlock(&ctx->fp->lock);
	cancel_delayed_work_sync(&ctx->bl_work);

	return 0;
}

static const struct drm_display_mode ea8076_mode = {
	.clock = (1080 + 64 + 20 + 64) * (2340 + 64 + 20 + 164) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 64,
	.hsync_end = 1080 + 64 + 20,
	.htotal = 1080 + 64 + 20 + 64,
	.vdisplay = 2340,
	.vsync_start = 2340 + 64,
	.vsync_end = 2340 + 64 + 20,
	.vtotal = 2340 + 64 + 20 + 164,
	.width_mm = 68,
	.height_mm = 147,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int ea8076_get_modes(struct drm_panel *panel,
					struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &ea8076_mode);
}


static int ea8076_disable(struct drm_panel *panel)
{
	struct ea8076 *ctx = to_ea8076(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	cancel_delayed_work_sync(&ctx->bl_work);
	mutex_lock(&ctx->fp->lock);
	ea8076_fp_off_locked(ctx->fp);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x28, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 120);
	if (!dsi_ctx.accum_err)
		ea8076_fp_panel_off_locked(ctx->fp);
	mutex_unlock(&ctx->fp->lock);

	return dsi_ctx.accum_err;
}

static int ea8076_enable(struct drm_panel *panel)
{
	struct ea8076 *ctx = to_ea8076(panel);
	int ret;

	mutex_lock(&ctx->fp->lock);
	ea8076_fp_panel_off_locked(ctx->fp);
	/* 完整重新初始化：从睡眠回来只发 0x29 是点不亮的 */
	ea8076_reset(ctx);
	ret = ea8076_on(ctx);
	if (ret)
		goto out;

	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi,
						       ctx->bl_pending);
	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	if (!ret) {
		ctx->bl_current = ctx->bl_pending;
		ctx->fp->panel_on = true;
	}
out:
	mutex_unlock(&ctx->fp->lock);
	return ret;
}

static const struct drm_panel_funcs ea8076_panel_funcs = {
	.disable = ea8076_disable,
	.enable = ea8076_enable,
	.prepare = ea8076_prepare,
	.unprepare = ea8076_unprepare,
	.get_modes = ea8076_get_modes,
};

#define EA8076_BL_STEP_MS	20
#define EA8076_BL_MIN_STEP	8

/* v125: 亮度策略运行时可调，刷一次即可现场找「柔和又不闪」的临界值。
 * wb_debounce_ms : 停手后多久发第一条 DCS（0=立即，默认 80ms）
 * wb_step_ms     : 0=一次跳到目标；>0=每步间隔（ms），做分步渐变
 * wb_step_delta  : 每步最大亮度变化量
 * 都在 /sys/class/backlight/ae94000.dsi.0/ 下，可 root 写入。
 */
static unsigned int wb_debounce_ms = 80;
static unsigned int wb_step_ms = 0;
static unsigned int wb_step_delta = 64;

static ssize_t wb_debounce_ms_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(wb_debounce_ms));
}
static ssize_t wb_debounce_ms_store(struct device *dev,
	struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);
	if (ret || v > 2000)
		return -EINVAL;
	WRITE_ONCE(wb_debounce_ms, v);
	return count;
}
static DEVICE_ATTR_RW(wb_debounce_ms);

static ssize_t wb_step_ms_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(wb_step_ms));
}
static ssize_t wb_step_ms_store(struct device *dev,
	struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);
	if (ret || v > 2000)
		return -EINVAL;
	WRITE_ONCE(wb_step_ms, v);
	return count;
}
static DEVICE_ATTR_RW(wb_step_ms);

static ssize_t wb_step_delta_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(wb_step_delta));
}
static ssize_t wb_step_delta_store(struct device *dev,
	struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);
	if (ret || v == 0 || v > 2047)
		return -EINVAL;
	WRITE_ONCE(wb_step_delta, v);
	return count;
}
static DEVICE_ATTR_RW(wb_step_delta);

static void ea8076_bl_work(struct work_struct *work)
{
	struct ea8076 *ctx = container_of(to_delayed_work(work), struct ea8076, bl_work);
	struct mipi_dsi_device *dsi = ctx->dsi;
	unsigned int step_ms = READ_ONCE(wb_step_ms);
	unsigned int delta = READ_ONCE(wb_step_delta);
	u16 target, cur, next, diff;
	bool again = false;
	
	mutex_lock(&ctx->fp->lock);
	if (!ctx->fp->panel_on || ctx->fp->active)
		goto out;
	target = ctx->bl_pending;
	cur = ctx->bl_current;
	
	if (cur != target) {
		diff = (target > cur) ? (target - cur) : (cur - target);
		if (step_ms && delta && diff > delta)
			next = (target > cur) ? (cur + delta) : (cur - delta);
		else
			next = target;
		
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		if (mipi_dsi_dcs_set_display_brightness_large(dsi, next) == 0)
			ctx->bl_current = next;
		dsi->mode_flags |= MIPI_DSI_MODE_LPM;
		
		again = step_ms && (ctx->bl_current != target);
	}
out:
	ctx->bl_queued = again;
	if (again)
		schedule_delayed_work(&ctx->bl_work, msecs_to_jiffies(step_ms));
	mutex_unlock(&ctx->fp->lock);
}

static int ea8076_bl_update_status(struct backlight_device *bl)
{
	struct ea8076 *ctx = bl_get_data(bl);
	unsigned int deb = READ_ONCE(wb_debounce_ms);
	unsigned int step = READ_ONCE(wb_step_ms);
	int ret = 0;

	mutex_lock(&ctx->fp->lock);
	ctx->bl_pending = backlight_get_brightness(bl);
	if (!ctx->fp->panel_on)
		goto out;
	if (ctx->fp->active) {
		if (!ctx->bl_pending)
			ret = ea8076_fp_off_locked(ctx->fp);
		goto out;
	}
	if (step == 0) {
		/* 单次跳变模式：每次写入都把定时器推后，停手后发 1 条 DCS */
		ctx->bl_queued = true;
		mod_delayed_work(system_wq, &ctx->bl_work, msecs_to_jiffies(deb));
	} else if (!ctx->bl_queued) {
		/* 渐变模式：立即起步，后续由 work 自己按 step_ms 继续 */
		ctx->bl_queued = true;
		mod_delayed_work(system_wq, &ctx->bl_work, 0);
	}
out:
	mutex_unlock(&ctx->fp->lock);
	return ret;
}

static int ea8076_bl_get_brightness(struct backlight_device *bl)
{
	struct ea8076 *ctx = bl_get_data(bl);

	return READ_ONCE(ctx->bl_current);
}

static const struct backlight_ops ea8076_bl_ops = {
	.update_status = ea8076_bl_update_status,
	.get_brightness = ea8076_bl_get_brightness,
};

static struct backlight_device *
ea8076_create_backlight(struct ea8076 *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 1023,
		.max_brightness = 2047,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
						&ea8076_bl_ops, &props);
}

static int ea8076_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct ea8076 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct ea8076, panel,
				   &ea8076_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
					"Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	ctx->bl_pending = 1023;
	ctx->bl_current = ctx->bl_pending;
	ret = ea8076_fp_init(ctx);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&ctx->bl_work, ea8076_bl_work);
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO_BURST | MIPI_DSI_MODE_LPM;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = ea8076_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
					"Failed to create backlight\n");

	(void)device_create_file(&ctx->panel.backlight->dev, &dev_attr_wb_debounce_ms);
	(void)device_create_file(&ctx->panel.backlight->dev, &dev_attr_wb_step_ms);
	(void)device_create_file(&ctx->panel.backlight->dev, &dev_attr_wb_step_delta);

	drm_panel_add(&ctx->panel);

	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	ret = misc_register(&ctx->fp->misc);
	if (ret) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to register fingerprint illumination\n");
	}
	return 0;
}

static void ea8076_remove(struct mipi_dsi_device *dsi)
{
	struct ea8076 *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_remove(&ctx->panel);
	ea8076_fp_remove(ctx->fp);
	cancel_delayed_work_sync(&ctx->bl_work);
}

static const struct of_device_id ea8076_of_match[] = {
	{ .compatible = "samsung,ea8076" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ea8076_of_match);

static struct mipi_dsi_driver ea8076_driver = {
	.probe = ea8076_probe,
	.remove = ea8076_remove,
	.driver = {
		.name = "panel-samsung-ea8076",
		.of_match_table = ea8076_of_match,
	},
};
module_mipi_dsi_driver(ea8076_driver);

MODULE_AUTHOR("Danila Tikhonov <danila@jiaxyga.com>");
MODULE_DESCRIPTION("Samsung EA8076 AMOLED panel (Xiaomi Mi 9)");
MODULE_LICENSE("GPL");
