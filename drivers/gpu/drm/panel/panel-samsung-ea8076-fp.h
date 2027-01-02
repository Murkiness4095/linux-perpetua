/* SPDX-License-Identifier: GPL-2.0-only */

#define EA8076_FP_TIMEOUT_MS	3000

struct ea8076_fp {
	struct kref refs;
	struct mutex lock;
	struct miscdevice misc;
	struct delayed_work timeout;
	struct ea8076 *ctx;
	bool opened;
	bool panel_on;
	bool active;
	bool elvss_valid;
	u8 elvss;
};

static void ea8076_fp_write_elvss(struct mipi_dsi_multi_context *seq, u8 value)
{
	u8 command[] = { 0xb7, value };

	mipi_dsi_dcs_write_seq_multi(seq, 0xb0, 0x07);
	mipi_dsi_dcs_write_buffer_multi(seq, command, sizeof(command));
}

static int ea8076_fp_off_locked(struct ea8076_fp *fp)
{
	struct ea8076 *ctx = fp->ctx;
	struct mipi_dsi_multi_context seq;
	struct mipi_dsi_device *dsi;
	unsigned long flags;
	u8 brightness[3];

	cancel_delayed_work(&fp->timeout);
	if (!fp->active)
		return 0;
	if (!ctx || !fp->panel_on) {
		fp->active = false;
		return 0;
	}
	if (!fp->elvss_valid)
		return -EIO;

	dsi = ctx->dsi;
	seq = (struct mipi_dsi_multi_context) { .dsi = dsi };
	flags = dsi->mode_flags;
	/* Stock exit uses HS for the HBM transition and waits for it to settle. */
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_seq_multi(&seq, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20);
	mipi_dsi_msleep(&seq, 16);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xb7, 0x01, 0x4b);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xb0, 0x03);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xb7, 0x49);
	ea8076_fp_write_elvss(&seq, fp->elvss);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0xa5, 0xa5);
	dsi->mode_flags = flags & ~MIPI_DSI_MODE_LPM;
	brightness[0] = MIPI_DCS_SET_DISPLAY_BRIGHTNESS;
	brightness[1] = ctx->bl_pending >> 8;
	brightness[2] = ctx->bl_pending & 0xff;
	mipi_dsi_dcs_write_buffer_multi(&seq, brightness, sizeof(brightness));
	dsi->mode_flags = flags;
	if (seq.accum_err) {
		mod_delayed_work(system_wq, &fp->timeout, msecs_to_jiffies(1000));
		return seq.accum_err;
	}

	ctx->bl_current = ctx->bl_pending;
	fp->active = false;
	return 0;
}

static int ea8076_fp_on_locked(struct ea8076_fp *fp)
{
	struct ea8076 *ctx = fp->ctx;
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_multi_context seq = { .dsi = dsi };
	unsigned long flags = dsi->mode_flags;
	ssize_t ret;

	if (!fp->panel_on || !ctx->bl_pending)
		return -EHOSTDOWN;
	if (fp->active)
		return 0;

	/* B7 at offset 7 contains this panel's ELVSS trim and dimming bit. */
	mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xb0, 0x07);
	ret = seq.accum_err;
	if (!ret)
		ret = mipi_dsi_set_maximum_return_packet_size(dsi, 1);
	if (!ret)
		ret = mipi_dsi_dcs_read(dsi, 0xb7, &fp->elvss, 1);
	seq.accum_err = 0;
	mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0xa5, 0xa5);
	if (ret < 0)
		return ret;
	if (ret != 1)
		return -EIO;
	if (seq.accum_err)
		return seq.accum_err;
	fp->elvss_valid = true;

	fp->active = true;
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xb0, 0x03);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xb7, 0xc9);
	ea8076_fp_write_elvss(&seq, fp->elvss & 0x7f);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xb7, 0x01, 0x43);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&seq, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0xe0);
	mipi_dsi_msleep(&seq, 16);
	dsi->mode_flags = flags;
	if (seq.accum_err) {
		ea8076_fp_off_locked(fp);
		return seq.accum_err;
	}

	mod_delayed_work(system_wq, &fp->timeout,
			 msecs_to_jiffies(EA8076_FP_TIMEOUT_MS));
	return 0;
}

static void ea8076_fp_timeout(struct work_struct *work)
{
	struct ea8076_fp *fp = container_of(to_delayed_work(work),
					   struct ea8076_fp, timeout);

	mutex_lock(&fp->lock);
	if (fp->ctx && ea8076_fp_off_locked(fp))
		dev_err_ratelimited(&fp->ctx->dsi->dev, "Failed to restore fingerprint illumination\n");
	mutex_unlock(&fp->lock);
}

static void ea8076_fp_panel_off_locked(struct ea8076_fp *fp)
{
	fp->panel_on = false;
	fp->active = false;
	cancel_delayed_work(&fp->timeout);
}

static void ea8076_fp_free(struct kref *refs)
{
	struct ea8076_fp *fp = container_of(refs, struct ea8076_fp, refs);

	mutex_destroy(&fp->lock);
	kfree(fp);
}

static void ea8076_fp_put(void *data)
{
	struct ea8076_fp *fp = data;

	kref_put(&fp->refs, ea8076_fp_free);
}

static int ea8076_fp_open(struct inode *inode, struct file *file)
{
	struct ea8076_fp *fp = container_of(file->private_data,
					   struct ea8076_fp, misc);
	int ret = 0;

	mutex_lock(&fp->lock);
	if (!fp->ctx) {
		ret = -ENODEV;
	} else if (fp->opened || fp->active) {
		ret = -EBUSY;
	} else {
		fp->opened = true;
		kref_get(&fp->refs);
		file->private_data = fp;
	}
	mutex_unlock(&fp->lock);

	return ret ?: nonseekable_open(inode, file);
}

static int ea8076_fp_release(struct inode *inode, struct file *file)
{
	struct ea8076_fp *fp = file->private_data;

	mutex_lock(&fp->lock);
	if (fp->ctx)
		ea8076_fp_off_locked(fp);
	fp->opened = false;
	mutex_unlock(&fp->lock);
	ea8076_fp_put(fp);
	return 0;
}

static long ea8076_fp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ea8076_fp *fp = file->private_data;
	void __user *ptr = (void __user *)arg;
	struct fp_illumination_info info = {
		.version = 1,
		.panel_width = 1080,
		.panel_height = 2340,
		.max_duration_ms = EA8076_FP_TIMEOUT_MS,
		.compatible = "samsung,ea8076",
	};
	int ret = 0;
	u32 on;

	if (cmd == FP_ILLUMINATION_SET) {
		if (copy_from_user(&on, ptr, sizeof(on)))
			return -EFAULT;
		if (on > 1)
			return -EINVAL;
	}

	mutex_lock(&fp->lock);
	if (!fp->ctx) {
		ret = -ENODEV;
	} else if (cmd == FP_ILLUMINATION_SET) {
		ret = on ? ea8076_fp_on_locked(fp) : ea8076_fp_off_locked(fp);
	} else if (cmd == FP_ILLUMINATION_GET_INFO) {
		info.enabled = fp->active;
		info.panel_on = fp->panel_on;
	} else {
		ret = -ENOTTY;
	}
	mutex_unlock(&fp->lock);

	if (!ret && cmd == FP_ILLUMINATION_GET_INFO && copy_to_user(ptr, &info, sizeof(info)))
		return -EFAULT;
	return ret;
}

static const struct file_operations ea8076_fp_fops = {
	.owner = THIS_MODULE,
	.open = ea8076_fp_open,
	.release = ea8076_fp_release,
	.unlocked_ioctl = ea8076_fp_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static int ea8076_fp_init(struct ea8076 *ctx)
{
	struct ea8076_fp *fp = kzalloc_obj(*fp);

	if (!fp)
		return -ENOMEM;

	kref_init(&fp->refs);
	mutex_init(&fp->lock);
	INIT_DELAYED_WORK(&fp->timeout, ea8076_fp_timeout);
	fp->ctx = ctx;
	fp->misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR,
		.name = "fp_illumination",
		.fops = &ea8076_fp_fops,
		.parent = &ctx->dsi->dev,
		.mode = 0600,
	};
	ctx->fp = fp;
	return devm_add_action_or_reset(&ctx->dsi->dev, ea8076_fp_put, fp);
}

static void ea8076_fp_remove(struct ea8076_fp *fp)
{
	misc_deregister(&fp->misc);
	mutex_lock(&fp->lock);
	if (fp->ctx && ea8076_fp_off_locked(fp))
		gpiod_set_value_cansleep(fp->ctx->reset_gpio, 1);
	ea8076_fp_panel_off_locked(fp);
	fp->ctx = NULL;
	mutex_unlock(&fp->lock);
	cancel_delayed_work_sync(&fp->timeout);
}
