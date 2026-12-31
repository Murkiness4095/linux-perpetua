// SPDX-License-Identifier: GPL-2.0-only
/*
 * Userspace character device interface for preloaded Qualcomm QSEECOM
 * trusted applications and listener callbacks.
 */

#include <linux/align.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/elf.h>
#include <linux/firmware.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kref.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <uapi/linux/qcom_qseecom.h>

#define QSEECOM_LISTENER_TIMEOUT	(10 * HZ)
#define QSEECOM_MAX_SEGMENTS	64
#define QSEECOM_MAX_IMAGE_SIZE	SZ_8M
#define QSEECOM_WORKSPACE_SIZE	SZ_2M
#define QSEECOM_CDSP_SIZE	SZ_4M
#define QSEECOM_VMID_HLOS	0x03
#define QSEECOM_VMID_CP_CDSP	0x2a

struct qcom_qseecom_listener {
	struct list_head node;
	struct kref refcount;
	u32 id;
	struct qcom_tzmem_pool *pool;
	void *buf;
	size_t size;
	size_t alloc_size;

	/* Protects pending/in-flight/ready/closing state */
	spinlock_t lock;
	wait_queue_head_t req_wq;
	wait_queue_head_t rsp_wq;
	bool req_pending;
	bool in_flight;
	bool rsp_ready;
	bool closing;
	int rsp_status;
};

struct qcom_qseecom_file {
	/* Application start/stop is independent from listener service calls. */
	struct mutex app_lock;
	struct mutex listener_lock;
	struct qcom_qseecom_listener *listener;
	void *workspace;
	phys_addr_t workspace_addr;
	u32 app_id;
	bool cepheus;
};

static struct qcom_tzmem_pool *qseecom_pool;
static struct platform_device *qseecom_pdev;
static DEFINE_MUTEX(qseecom_state_lock);
static DECLARE_WAIT_QUEUE_HEAD(qseecom_state_wq);
static unsigned int qseecom_open_count;
static bool qseecom_removing;
static DEFINE_MUTEX(qseecom_listeners_lock);
static LIST_HEAD(qseecom_listeners);
static DEFINE_MUTEX(qseecom_cdsp_lock);
static phys_addr_t qseecom_cdsp_addr;
static bool qseecom_cdsp_busy;

static void qseecom_listener_free(struct kref *kref)
{
	struct qcom_qseecom_listener *l =
		container_of(kref, struct qcom_qseecom_listener, refcount);

	if (l->buf) {
		memzero_explicit(l->buf, l->alloc_size);
		qcom_tzmem_free(l->buf);
	}
	if (l->pool)
		qcom_tzmem_pool_free(l->pool);
	kfree(l);
}

static struct qcom_qseecom_listener *qseecom_listener_find_get(u32 id)
{
	struct qcom_qseecom_listener *l;

	mutex_lock(&qseecom_listeners_lock);
	list_for_each_entry(l, &qseecom_listeners, node) {
		if (l->id == id) {
			kref_get(&l->refcount);
			mutex_unlock(&qseecom_listeners_lock);
			return l;
		}
	}
	mutex_unlock(&qseecom_listeners_lock);
	return NULL;
}

static int qseecom_dispatch_listener(u32 listener_id, void *ctx)
{
	struct qcom_qseecom_listener *l;
	unsigned long flags;
	long waited;
	int ret = -ENOENT;

	(void)ctx;

	l = qseecom_listener_find_get(listener_id);
	if (!l)
		return -ENOENT;

	spin_lock_irqsave(&l->lock, flags);
	if (l->closing) {
		spin_unlock_irqrestore(&l->lock, flags);
		kref_put(&l->refcount, qseecom_listener_free);
		return -ENODEV;
	}
	l->req_pending = true;
	l->in_flight = false;
	l->rsp_ready = false;
	l->rsp_status = -EIO;
	spin_unlock_irqrestore(&l->lock, flags);

	wake_up_interruptible(&l->req_wq);

	waited = wait_event_timeout(l->rsp_wq,
				    READ_ONCE(l->rsp_ready) ||
				    READ_ONCE(l->closing),
				    QSEECOM_LISTENER_TIMEOUT);

	spin_lock_irqsave(&l->lock, flags);
	if (l->rsp_ready) {
		ret = l->rsp_status;
		l->rsp_ready = false;
	} else if (l->closing) {
		l->req_pending = false;
		l->in_flight = false;
		ret = -ENODEV;
	} else if (waited == 0) {
		l->req_pending = false;
		l->in_flight = false;
		ret = -ETIMEDOUT;
	}
	spin_unlock_irqrestore(&l->lock, flags);

	kref_put(&l->refcount, qseecom_listener_free);
	return ret;
}

static int qseecom_image_segments(const struct firmware *mdt, u32 *count)
{
	if (mdt->size < EI_NIDENT || memcmp(mdt->data, ELFMAG, SELFMAG))
		return -EINVAL;

	switch (mdt->data[EI_CLASS]) {
	case ELFCLASS32: {
		const struct elf32_hdr *header = (const void *)mdt->data;

		if (mdt->size < sizeof(*header) ||
		    header->e_phentsize != sizeof(struct elf32_phdr) ||
		    header->e_phoff > mdt->size ||
		    header->e_phnum > (mdt->size - header->e_phoff) /
				       header->e_phentsize)
			return -EINVAL;
		*count = header->e_phnum;
		break;
	}
	case ELFCLASS64: {
		const struct elf64_hdr *header = (const void *)mdt->data;

		if (mdt->size < sizeof(*header) ||
		    header->e_phentsize != sizeof(struct elf64_phdr) ||
		    header->e_phoff > mdt->size ||
		    header->e_phnum > (mdt->size - header->e_phoff) /
				       header->e_phentsize)
			return -EINVAL;
		*count = header->e_phnum;
		break;
	}
	default:
		return -EINVAL;
	}

	return *count && *count <= QSEECOM_MAX_SEGMENTS ? 0 : -EINVAL;
}

static int qseecom_load_image(const char *name, void **image,
			      size_t *mdt_len, size_t *image_len)
{
	const struct firmware *mdt = NULL;
	const struct firmware *segments[QSEECOM_MAX_SEGMENTS] = {};
	char filename[QCOM_QSEECOM_APP_NAME_MAX + 5];
	size_t total, offset;
	u32 count, i, loaded = 0;
	int ret;

	*image = NULL;
	if (!qseecom_pdev)
		return -ENODEV;
	if (strchr(name, '/') || strchr(name, '\\'))
		return -EINVAL;

	ret = snprintf(filename, sizeof(filename), "%s.mdt", name);
	if (ret < 0 || ret >= sizeof(filename))
		return -EINVAL;
	ret = request_firmware(&mdt, filename, &qseecom_pdev->dev);
	if (ret)
		return ret;
	ret = qseecom_image_segments(mdt, &count);
	if (ret)
		goto out_mdt;

	total = mdt->size;
	if (total > QSEECOM_MAX_IMAGE_SIZE) {
		ret = -EFBIG;
		goto out_mdt;
	}
	for (i = 0; i < count; i++) {
		ret = snprintf(filename, sizeof(filename), "%s.b%02u", name, i);
		if (ret < 0 || ret >= sizeof(filename)) {
			ret = -EINVAL;
			goto out_segments;
		}
		ret = request_firmware(&segments[i], filename, &qseecom_pdev->dev);
		if (ret)
			goto out_segments;
		loaded = i + 1;
		if (segments[i]->size > QSEECOM_MAX_IMAGE_SIZE - total) {
			ret = -EFBIG;
			goto out_segments;
		}
		total += segments[i]->size;
	}

	*image = kvmalloc(total, GFP_KERNEL);
	if (!*image) {
		ret = -ENOMEM;
		goto out_segments;
	}
	memcpy(*image, mdt->data, mdt->size);
	offset = mdt->size;
	for (i = 0; i < count; i++) {
		memcpy(*image + offset, segments[i]->data, segments[i]->size);
		offset += segments[i]->size;
	}
	*mdt_len = mdt->size;
	*image_len = total;
	ret = 0;

out_segments:
	while (loaded)
		release_firmware(segments[--loaded]);
	if (ret && *image) {
		kvfree(*image);
		*image = NULL;
	}
out_mdt:
	release_firmware(mdt);
	return ret;
}

static int qseecom_app_open(struct inode *inode, struct file *file)
{
	struct qcom_qseecom_file *priv;
	int ret = 0;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	mutex_lock(&qseecom_state_lock);
	if (!qseecom_pool || qseecom_removing)
		ret = -ENODEV;
	else
		qseecom_open_count++;
	mutex_unlock(&qseecom_state_lock);
	if (ret)
		return ret;

	priv = kzalloc_obj(*priv);
	if (!priv) {
		mutex_lock(&qseecom_state_lock);
		qseecom_open_count--;
		wake_up_all(&qseecom_state_wq);
		mutex_unlock(&qseecom_state_lock);
		return -ENOMEM;
	}

	mutex_init(&priv->app_lock);
	mutex_init(&priv->listener_lock);
	file->private_data = priv;
	return 0;
}

static void qseecom_free_workspace(struct qcom_qseecom_file *priv)
{
	if (!priv->workspace)
		return;

	memzero_explicit(priv->workspace, QSEECOM_WORKSPACE_SIZE);
	qcom_tzmem_free(priv->workspace);
	priv->workspace = NULL;
	mutex_lock(&qseecom_cdsp_lock);
	qseecom_cdsp_busy = false;
	mutex_unlock(&qseecom_cdsp_lock);
}

static int qseecom_app_release(struct inode *inode, struct file *file)
{
	struct qcom_qseecom_file *priv = file->private_data;
	struct qcom_qseecom_listener *l;
	unsigned long flags;

	if (!priv)
		return 0;

	mutex_lock(&priv->app_lock);
	if (!priv->app_id || !qcom_scm_qseecom_app_shutdown(priv->app_id))
		qseecom_free_workspace(priv);
	else if (priv->workspace)
		pr_err("qseecom: retaining fingerprint buffers after failed app shutdown\n");
	mutex_unlock(&priv->app_lock);

	mutex_lock(&priv->listener_lock);
	l = priv->listener;
	priv->listener = NULL;
	if (l) {
		mutex_lock(&qseecom_listeners_lock);
		list_del_init(&l->node);
		mutex_unlock(&qseecom_listeners_lock);

		spin_lock_irqsave(&l->lock, flags);
		l->closing = true;
		spin_unlock_irqrestore(&l->lock, flags);

		wake_up_interruptible_all(&l->req_wq);
		wake_up_all(&l->rsp_wq);

		/*
		 * Serialized against in-flight app_send transactions in
		 * qcom_scm, so TZ has completed using l->buf before we drop
		 * our reference.
		 */
		qcom_scm_qseecom_listener_unregister(l->id);
		kref_put(&l->refcount, qseecom_listener_free);
	}
	mutex_unlock(&priv->listener_lock);

	kfree(priv);
	mutex_lock(&qseecom_state_lock);
	qseecom_open_count--;
	wake_up_all(&qseecom_state_wq);
	mutex_unlock(&qseecom_state_lock);
	return 0;
}

static long qseecom_ioc_lookup(void __user *argp)
{
	struct qcom_qseecom_lookup lk;
	size_t len;
	int ret;

	if (copy_from_user(&lk, argp, sizeof(lk)))
		return -EFAULT;
	if (lk.reserved)
		return -EINVAL;

	len = strnlen(lk.name, sizeof(lk.name));
	if (!len || len == sizeof(lk.name))
		return -EINVAL;

	ret = qcom_scm_qseecom_app_get_id(lk.name, &lk.app_id);
	if (ret)
		return ret;

	if (copy_to_user(argp, &lk, sizeof(lk)))
		return -EFAULT;

	return 0;
}

static long qseecom_ioc_start(struct qcom_qseecom_file *priv, void __user *argp)
{
	struct qcom_qseecom_app_start start;
	void *image;
	size_t mdt_len, image_len, len;
	u32 app_id;
	int ret;

	if (copy_from_user(&start, argp, sizeof(start)))
		return -EFAULT;
	if (start.reserved)
		return -EINVAL;
	len = strnlen(start.name, sizeof(start.name));
	if (!len || len == sizeof(start.name))
		return -EINVAL;

	mutex_lock(&priv->app_lock);
	if (priv->app_id) {
		ret = -EBUSY;
		goto out_unlock;
	}
	ret = qseecom_load_image(start.name, &image, &mdt_len, &image_len);
	if (ret)
		goto out_unlock;
	ret = qcom_scm_qseecom_app_start(image, mdt_len, image_len, &app_id,
		qseecom_dispatch_listener, NULL);
	kvfree(image);
	if (ret)
		goto out_unlock;
	if (!app_id) {
		ret = -EIO;
		goto out_unlock;
	}
	priv->app_id = app_id;
	priv->cepheus = !strcmp(start.name, "gfcep") &&
			of_machine_is_compatible("xiaomi,cepheus");
	start.app_id = app_id;
	if (copy_to_user(argp, &start, sizeof(start))) {
		qcom_scm_qseecom_app_shutdown(priv->app_id);
		priv->app_id = 0;
		ret = -EFAULT;
	}

out_unlock:
	mutex_unlock(&priv->app_lock);
	return ret;
}

static long qseecom_ioc_stop(struct qcom_qseecom_file *priv, void __user *argp)
{
	struct qcom_qseecom_app_stop stop;
	int ret;

	if (copy_from_user(&stop, argp, sizeof(stop)))
		return -EFAULT;
	if (stop.reserved)
		return -EINVAL;

	mutex_lock(&priv->app_lock);
	if (!priv->app_id || stop.app_id != priv->app_id) {
		ret = -EINVAL;
		goto out_unlock;
	}
	ret = qcom_scm_qseecom_app_shutdown(priv->app_id);
	if (!ret) {
		priv->app_id = 0;
		qseecom_free_workspace(priv);
	}

out_unlock:
	mutex_unlock(&priv->app_lock);
	return ret;
}

static int qseecom_prepare_cdsp(void)
{
	const struct qcom_scm_vmperm cdsp = {
		.vmid = QSEECOM_VMID_CP_CDSP,
		.perm = QCOM_SCM_PERM_RWX,
	};
	struct device_node *fp, *node;
	struct reserved_mem *mem;
	u64 owner = BIT_ULL(QSEECOM_VMID_HLOS);
	int ret = 0;

	mutex_lock(&qseecom_cdsp_lock);
	if (qseecom_cdsp_busy) {
		ret = -EBUSY;
		goto out;
	}
	if (!qseecom_cdsp_addr) {
		fp = of_find_compatible_node(NULL, NULL, "xiaomi,cepheus-goodix-fingerprint");
		node = fp ? of_parse_phandle(fp, "memory-region", 0) : NULL;
		of_node_put(fp);
		mem = node ? of_reserved_mem_lookup(node) : NULL;
		if (!mem || mem->size < QSEECOM_CDSP_SIZE ||
		    !IS_ALIGNED(mem->base, PAGE_SIZE) ||
		    !of_property_read_bool(node, "no-map") ||
		    !mem->base || mem->base > U32_MAX - (QSEECOM_CDSP_SIZE - 1)) {
			of_node_put(node);
			ret = -ENODEV;
			goto out;
		}
		of_node_put(node);
		ret = qcom_scm_assign_mem(mem->base, QSEECOM_CDSP_SIZE, &owner, &cdsp, 1);
		if (ret) {
			ret = ret < 0 ? ret : -EIO;
			goto out;
		}
		qseecom_cdsp_addr = mem->base;
	}
	qseecom_cdsp_busy = true;
out:
	mutex_unlock(&qseecom_cdsp_lock);
	return ret;
}

static int qseecom_prepare_workspace(struct qcom_qseecom_file *priv)
{
	phys_addr_t addr;
	void *workspace;
	int ret;

	if (priv->workspace)
		return 0;

	workspace = qcom_tzmem_alloc(qseecom_pool, QSEECOM_WORKSPACE_SIZE, GFP_KERNEL);
	if (!workspace)
		return -ENOMEM;

	addr = qcom_tzmem_to_phys(workspace);
	if (!addr || addr > U32_MAX - (QSEECOM_WORKSPACE_SIZE - 1)) {
		qcom_tzmem_free(workspace);
		return -EOVERFLOW;
	}

	ret = qseecom_prepare_cdsp();
	if (ret) {
		qcom_tzmem_free(workspace);
		return ret;
	}
	memset(workspace, 0, QSEECOM_WORKSPACE_SIZE);
	priv->workspace = workspace;
	priv->workspace_addr = addr;
	return 0;
}

static int qseecom_send(struct qcom_qseecom_file *priv,
			const struct qcom_qseecom_send *send,
			const struct qcom_qseecom_send_modified *mod)
{
	size_t req_aligned, rsp_aligned, total;
	void *buf, *rsp;
	int ret, i;

	if (send->reserved || !send->app_id || !send->req_len || !send->rsp_len)
		return -EINVAL;
	if (send->req_len > QCOM_QSEECOM_MAX_SEND_BUF ||
	    send->rsp_len > QCOM_QSEECOM_MAX_SEND_BUF)
		return -EINVAL;

	req_aligned = ALIGN(send->req_len, 64);
	rsp_aligned = ALIGN(send->rsp_len, 64);
	total = req_aligned + rsp_aligned;
	if (mod) {
		if (!mod->payload_len || mod->payload_len > QSEECOM_WORKSPACE_SIZE ||
		    mod->patch_offsets[0] == mod->patch_offsets[1] ||
		    mod->patch_offsets[0] == mod->patch_offsets[2] ||
		    mod->patch_offsets[1] == mod->patch_offsets[2] ||
		    send->req_len < sizeof(__le32))
			return -EINVAL;
		for (i = 0; i < ARRAY_SIZE(mod->patch_offsets); i++) {
			if (!IS_ALIGNED(mod->patch_offsets[i], sizeof(__le32)) ||
			    mod->patch_offsets[i] > send->req_len - sizeof(__le32))
				return -EINVAL;
		}
	}
	if (total > QCOM_QSEECOM_MAX_SEND_BUF)
		return -EINVAL;

	buf = qcom_tzmem_alloc(qseecom_pool, total, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	memset(buf, 0, total);
	rsp = buf + req_aligned;
	if (copy_from_user(buf, u64_to_user_ptr(send->req_ptr), send->req_len)) {
		ret = -EFAULT;
		goto out;
	}

	if (mod) {
		for (i = 0; i < ARRAY_SIZE(mod->patch_offsets); i++) {
			const __le32 *slot = buf + mod->patch_offsets[i];

			if (*slot) {
				ret = -EINVAL;
				goto out;
			}
		}
		ret = qseecom_prepare_workspace(priv);
		if (ret)
			goto out;
		if (copy_from_user(priv->workspace, u64_to_user_ptr(mod->payload_ptr),
				   mod->payload_len)) {
			ret = -EFAULT;
			goto out;
		}
		*(__le32 *)(buf + mod->patch_offsets[0]) = cpu_to_le32(priv->workspace_addr);
		*(__le32 *)(buf + mod->patch_offsets[1]) = cpu_to_le32(qseecom_cdsp_addr);
		*(__le32 *)(buf + mod->patch_offsets[2]) = cpu_to_le32(QSEECOM_CDSP_SIZE);
	}

	ret = qcom_scm_qseecom_app_send_cb(send->app_id, buf, send->req_len,
					   rsp, send->rsp_len,
					   qseecom_dispatch_listener, NULL);
	if (ret)
		goto out;
	if (copy_to_user(u64_to_user_ptr(send->rsp_ptr), rsp, send->rsp_len) ||
	    (mod && copy_to_user(u64_to_user_ptr(mod->payload_ptr), priv->workspace,
				 mod->payload_len)))
		ret = -EFAULT;

out:
	memzero_explicit(buf, total);
	qcom_tzmem_free(buf);
	return ret;
}

static long qseecom_ioc_send(void __user *argp)
{
	struct qcom_qseecom_send send;

	if (copy_from_user(&send, argp, sizeof(send)))
		return -EFAULT;
	return qseecom_send(NULL, &send, NULL);
}

static long qseecom_ioc_send_modified(struct qcom_qseecom_file *priv,
				     void __user *argp)
{
	struct qcom_qseecom_send_modified mod;
	int ret;

	if (copy_from_user(&mod, argp, sizeof(mod)))
		return -EFAULT;

	mutex_lock(&priv->app_lock);
	if (!priv->app_id || priv->app_id != mod.send.app_id)
		ret = -EINVAL;
	else if (!priv->cepheus)
		ret = -EOPNOTSUPP;
	else
		ret = qseecom_send(priv, &mod.send, &mod);
	mutex_unlock(&priv->app_lock);
	return ret;
}

static long qseecom_ioc_register_listener(struct qcom_qseecom_file *priv,
					  void __user *argp)
{
	struct qcom_qseecom_listener_reg reg;
	struct qcom_qseecom_listener *l, *iter;
	int ret;

	if (copy_from_user(&reg, argp, sizeof(reg)))
		return -EFAULT;
	if (!reg.listener_id || !reg.buf_size ||
	    reg.buf_size > QCOM_QSEECOM_MAX_LISTENER_BUF)
		return -EINVAL;

	mutex_lock(&priv->listener_lock);
	if (priv->listener) {
		mutex_unlock(&priv->listener_lock);
		return -EBUSY;
	}

	l = kzalloc_obj(*l);
	if (!l) {
		mutex_unlock(&priv->listener_lock);
		return -ENOMEM;
	}

	l->alloc_size = ALIGN(reg.buf_size, PAGE_SIZE);
	{
		struct qcom_tzmem_pool_config lcfg = {
			.initial_size	= l->alloc_size,
			.policy		= QCOM_TZMEM_POLICY_STATIC,
			.max_size	= l->alloc_size,
		};

		l->pool = qcom_tzmem_pool_new(&lcfg);
		if (IS_ERR(l->pool)) {
			ret = PTR_ERR(l->pool);
			l->pool = NULL;
			kfree(l);
			mutex_unlock(&priv->listener_lock);
			return ret;
		}
	}
	l->buf = qcom_tzmem_alloc(l->pool, l->alloc_size, GFP_KERNEL);
	if (!l->buf) {
		qcom_tzmem_pool_free(l->pool);
		kfree(l);
		mutex_unlock(&priv->listener_lock);
		return -ENOMEM;
	}
	memset(l->buf, 0, l->alloc_size);
	l->id = reg.listener_id;
	l->size = reg.buf_size;
	kref_init(&l->refcount);
	spin_lock_init(&l->lock);
	init_waitqueue_head(&l->req_wq);
	init_waitqueue_head(&l->rsp_wq);
	INIT_LIST_HEAD(&l->node);

	mutex_lock(&qseecom_listeners_lock);
	list_for_each_entry(iter, &qseecom_listeners, node) {
		if (iter->id == reg.listener_id) {
			mutex_unlock(&qseecom_listeners_lock);
			kref_put(&l->refcount, qseecom_listener_free);
			mutex_unlock(&priv->listener_lock);
			return -EEXIST;
		}
	}

	ret = qcom_scm_qseecom_listener_register(l->id, l->buf, l->alloc_size);
	if (ret) {
		mutex_unlock(&qseecom_listeners_lock);
		kref_put(&l->refcount, qseecom_listener_free);
		mutex_unlock(&priv->listener_lock);
		return ret;
	}

	list_add_tail(&l->node, &qseecom_listeners);
	mutex_unlock(&qseecom_listeners_lock);

	priv->listener = l;
	mutex_unlock(&priv->listener_lock);
	return 0;
}

static long qseecom_ioc_listener_wait(struct qcom_qseecom_file *priv,
				      void __user *argp)
{
	struct qcom_qseecom_listener_buf io;
	struct qcom_qseecom_listener *l;
	unsigned long flags;
	int ret;

	if (copy_from_user(&io, argp, sizeof(io)))
		return -EFAULT;

	mutex_lock(&priv->listener_lock);
	l = priv->listener;
	if (!l) {
		mutex_unlock(&priv->listener_lock);
		return -EINVAL;
	}
	if (io.buf_size != l->size) {
		mutex_unlock(&priv->listener_lock);
		return -EINVAL;
	}
	kref_get(&l->refcount);
	mutex_unlock(&priv->listener_lock);

	ret = wait_event_interruptible(l->req_wq,
				       READ_ONCE(l->req_pending) ||
				       READ_ONCE(l->closing));
	if (ret) {
		kref_put(&l->refcount, qseecom_listener_free);
		return ret;
	}

	spin_lock_irqsave(&l->lock, flags);
	if (l->closing) {
		spin_unlock_irqrestore(&l->lock, flags);
		kref_put(&l->refcount, qseecom_listener_free);
		return -ENODEV;
	}
	if (!l->req_pending) {
		spin_unlock_irqrestore(&l->lock, flags);
		kref_put(&l->refcount, qseecom_listener_free);
		return -EAGAIN;
	}
	l->req_pending = false;
	l->in_flight = true;
	spin_unlock_irqrestore(&l->lock, flags);

	if (copy_to_user(u64_to_user_ptr(io.buf_ptr), l->buf, l->size)) {
		spin_lock_irqsave(&l->lock, flags);
		l->in_flight = false;
		l->rsp_status = -EFAULT;
		l->rsp_ready = true;
		spin_unlock_irqrestore(&l->lock, flags);
		wake_up(&l->rsp_wq);
		kref_put(&l->refcount, qseecom_listener_free);
		return -EFAULT;
	}

	kref_put(&l->refcount, qseecom_listener_free);
	return 0;
}

static long qseecom_ioc_listener_reply(struct qcom_qseecom_file *priv,
				       void __user *argp)
{
	struct qcom_qseecom_listener_buf io;
	struct qcom_qseecom_listener *l;
	unsigned long flags;
	int ret = 0;

	if (copy_from_user(&io, argp, sizeof(io)))
		return -EFAULT;

	mutex_lock(&priv->listener_lock);
	l = priv->listener;
	if (!l || io.buf_size != l->size) {
		mutex_unlock(&priv->listener_lock);
		return -EINVAL;
	}
	kref_get(&l->refcount);
	mutex_unlock(&priv->listener_lock);

	spin_lock_irqsave(&l->lock, flags);
	if (l->closing || !l->in_flight) {
		spin_unlock_irqrestore(&l->lock, flags);
		kref_put(&l->refcount, qseecom_listener_free);
		return -EINVAL;
	}
	spin_unlock_irqrestore(&l->lock, flags);

	if (copy_from_user(l->buf, u64_to_user_ptr(io.buf_ptr), l->size))
		ret = -EFAULT;

	spin_lock_irqsave(&l->lock, flags);
	l->in_flight = false;
	l->rsp_status = ret ? ret : io.status;
	l->rsp_ready = true;
	spin_unlock_irqrestore(&l->lock, flags);

	wake_up(&l->rsp_wq);
	kref_put(&l->refcount, qseecom_listener_free);
	return ret;
}

static long qseecom_app_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	struct qcom_qseecom_file *priv = file->private_data;
	void __user *argp = (void __user *)arg;

	switch (cmd) {
	case QCOM_QSEECOM_IOC_LOOKUP:
		return qseecom_ioc_lookup(argp);
	case QCOM_QSEECOM_IOC_APP_START:
		return qseecom_ioc_start(priv, argp);
	case QCOM_QSEECOM_IOC_APP_STOP:
		return qseecom_ioc_stop(priv, argp);
	case QCOM_QSEECOM_IOC_SEND:
		return qseecom_ioc_send(argp);
	case QCOM_QSEECOM_IOC_SEND_MODIFIED:
		return qseecom_ioc_send_modified(priv, argp);
	case QCOM_QSEECOM_IOC_REGISTER_LISTENER:
		return qseecom_ioc_register_listener(priv, argp);
	case QCOM_QSEECOM_IOC_LISTENER_WAIT:
		return qseecom_ioc_listener_wait(priv, argp);
	case QCOM_QSEECOM_IOC_LISTENER_REPLY:
		return qseecom_ioc_listener_reply(priv, argp);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations qseecom_app_fops = {
	.owner		= THIS_MODULE,
	.open		= qseecom_app_open,
	.release	= qseecom_app_release,
	.unlocked_ioctl	= qseecom_app_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static struct miscdevice qseecom_app_miscdev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "qseecom_app",
	.fops	= &qseecom_app_fops,
	.mode	= 0600,
};

static int qcom_qseecom_app_probe(struct platform_device *pdev)
{
	struct qcom_tzmem_pool_config cfg = {
		/* Leave an 8 MiB DMA slot for signed app images on SM8150. */
		.initial_size	= SZ_4M,
		.policy		= QCOM_TZMEM_POLICY_ON_DEMAND,
		.increment	= SZ_128K,
		.max_size	= SZ_8M,
	};
	int ret;

	qseecom_pool = devm_qcom_tzmem_pool_new(&pdev->dev, &cfg);
	if (IS_ERR(qseecom_pool))
		return PTR_ERR(qseecom_pool);

	mutex_lock(&qseecom_state_lock);
	qseecom_pdev = pdev;
	qseecom_removing = false;
	ret = misc_register(&qseecom_app_miscdev);
	if (ret) {
		qseecom_pdev = NULL;
		qseecom_pool = NULL;
	}
	mutex_unlock(&qseecom_state_lock);
	return ret;
}

static void qcom_qseecom_app_remove(struct platform_device *pdev)
{
	misc_deregister(&qseecom_app_miscdev);
	mutex_lock(&qseecom_state_lock);
	qseecom_removing = true;
	mutex_unlock(&qseecom_state_lock);
	wait_event(qseecom_state_wq, qseecom_open_count == 0);
	mutex_lock(&qseecom_state_lock);
	qseecom_pdev = NULL;
	qseecom_pool = NULL;
	mutex_unlock(&qseecom_state_lock);
}

static struct platform_driver qcom_qseecom_app_driver = {
	.driver = {
		.name	= "qcom_qseecom_app",
	},
	.probe	= qcom_qseecom_app_probe,
	.remove	= qcom_qseecom_app_remove,
};
module_platform_driver(qcom_qseecom_app_driver);

MODULE_ALIAS("platform:qcom_qseecom_app");
MODULE_DESCRIPTION("Qualcomm QSEECOM userspace application and listener bridge");
MODULE_LICENSE("GPL");
