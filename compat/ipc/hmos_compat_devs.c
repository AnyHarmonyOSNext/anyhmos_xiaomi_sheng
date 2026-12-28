// SPDX-License-Identifier: GPL-2.0
/*
 * hmos_compat_devs.c
 * Non-Kirin-hardware HarmonyOS 7 kernel compatibility miscdevices for GKI 5.15:
 *   - /dev/dec         (sandbox directory policy store & version query)
 *   - /dev/code_sign   (software/non-RoT code-sign version & policy ack)
 *   - /dev/xpm         (per-tgid owner_id & region metadata)
 *   - /dev/dma_reclaim (codec buffer reclaim hint ack)
 *
 * Strictly bounded in-kernel tables, safe user copies, no vendor/hardware RoT claims.
 */

#define pr_fmt(fmt) "hmos_compat_devs: " fmt

#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/rwlock.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "hmos_compat_devs.h"

#define MAX_XPM_OWNERS 1024
#define MAX_DEC_POLICIES 256
#define DEC_POLICY_MAX_SIZE 736

struct xpm_owner_node {
	pid_t tgid;
	u32 owner_id;
	u32 flags;
	struct hlist_node link;
};

static DEFINE_HASHTABLE(g_xpm_owners, 8);
static DEFINE_RWLOCK(g_xpm_lock);
static unsigned int g_xpm_count;

struct dec_policy_slot {
	bool used;
	u32 cmd;
	u32 token;
	u8 data[DEC_POLICY_MAX_SIZE];
};

static DEFINE_RWLOCK(g_dec_lock);
static struct dec_policy_slot *g_dec_slots;
static unsigned int g_dec_next;

static int hmos_xpm_set_owner(u32 owner_id, u32 flags, bool update_flags)
{
	struct xpm_owner_node *node, *fresh = NULL;
	pid_t tgid = task_tgid_nr(current);
	unsigned long irqflags;
	int ret = 0;

	write_lock_irqsave(&g_xpm_lock, irqflags);
	hash_for_each_possible(g_xpm_owners, node, link, (unsigned long)tgid) {
		if (node->tgid == tgid) {
			if (update_flags)
				node->flags = flags;
			else
				node->owner_id = owner_id;
			goto out;
		}
	}
	if (g_xpm_count >= MAX_XPM_OWNERS) {
		ret = -ENOSPC;
		goto out;
	}
	write_unlock_irqrestore(&g_xpm_lock, irqflags);

	fresh = kzalloc(sizeof(*fresh), GFP_KERNEL);
	if (!fresh)
		return -ENOMEM;

	write_lock_irqsave(&g_xpm_lock, irqflags);
	hash_for_each_possible(g_xpm_owners, node, link, (unsigned long)tgid) {
		if (node->tgid == tgid) {
			if (update_flags)
				node->flags = flags;
			else
				node->owner_id = owner_id;
			write_unlock_irqrestore(&g_xpm_lock, irqflags);
			kfree(fresh);
			return 0;
		}
	}
	if (g_xpm_count >= MAX_XPM_OWNERS) {
		write_unlock_irqrestore(&g_xpm_lock, irqflags);
		kfree(fresh);
		return -ENOSPC;
	}
	fresh->tgid = tgid;
	if (update_flags)
		fresh->flags = flags;
	else
		fresh->owner_id = owner_id;
	hash_add(g_xpm_owners, &fresh->link, (unsigned long)tgid);
	g_xpm_count++;
out:
	write_unlock_irqrestore(&g_xpm_lock, irqflags);
	return ret;
}

static long hmos_dec_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	unsigned int size = _IOC_SIZE(cmd);
	u8 buf[DEC_POLICY_MAX_SIZE];

	if (cmd == 0x5413U || cmd == 0x5401U)
		return -ENOTTY;

	if (!uarg)
		return -EINVAL;

	/* GetDecVersion: 0x8010730d (16 bytes) */
	if (cmd == 0x8010730dU) {
		u32 ver[4] = { 1, 0, 0, 0 };
		return copy_to_user(uarg, ver, sizeof(ver)) ? -EFAULT : 0;
	}

	if (_IOC_TYPE(cmd) != 's' || size == 0 || size > sizeof(buf))
		return -EOPNOTSUPP;

	memset(buf, 0, size);
	if ((_IOC_DIR(cmd) & _IOC_WRITE) && copy_from_user(buf, uarg, size))
		return -EFAULT;

	/* Store bounded policy records in RAM for queries/diagnostics */
	if (size >= 8 && g_dec_slots &&
	    (cmd == 0xc2e07301U || cmd == 0xc2e07302U || cmd == 0xc2e0730bU ||
	     cmd == 0xc030730bU || cmd == 0xc2e0730cU)) {
		unsigned long flags;
		u32 idx;

		write_lock_irqsave(&g_dec_lock, flags);
		idx = g_dec_next % MAX_DEC_POLICIES;
		g_dec_next++;
		g_dec_slots[idx].used = true;
		g_dec_slots[idx].cmd = cmd;
		memcpy(&g_dec_slots[idx].token, buf, sizeof(u32));
		memcpy(g_dec_slots[idx].data, buf, size);
		write_unlock_irqrestore(&g_dec_lock, flags);
	}

	if ((_IOC_DIR(cmd) & _IOC_READ) && copy_to_user(uarg, buf, size))
		return -EFAULT;

	return 0;
}

static long hmos_codesign_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	unsigned int size = _IOC_SIZE(cmd);
	u8 buf[128];

	if (cmd == 0x5413U || cmd == 0x5401U)
		return -ENOTTY;

	if (!uarg)
		return -EINVAL;

	/* GetCodeSignVersion: 0x80086601 (8 bytes) */
	if (cmd == 0x80086601U) {
		u32 ver[2] = { 1, 0 };
		return copy_to_user(uarg, ver, sizeof(ver)) ? -EFAULT : 0;
	}

	if (_IOC_TYPE(cmd) != 'f' || size > sizeof(buf))
		return -EOPNOTSUPP;

	if (size > 0 && (_IOC_DIR(cmd) & _IOC_WRITE)) {
		if (copy_from_user(buf, uarg, size))
			return -EFAULT;
	}
	if (size > 0 && (_IOC_DIR(cmd) & _IOC_READ)) {
		memset(buf, 0, size);
		if (copy_to_user(uarg, buf, size))
			return -EFAULT;
	}
	return 0;
}

static long hmos_xpm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	unsigned int size = _IOC_SIZE(cmd);
	u8 buf[64];

	if (cmd == 0x5413U || cmd == 0x5401U)
		return -ENOTTY;

	if (!uarg)
		return -EINVAL;

	if (_IOC_TYPE(cmd) != 'E' || size > sizeof(buf))
		return -EOPNOTSUPP;

	memset(buf, 0, size);
	if (size > 0 && (_IOC_DIR(cmd) & _IOC_WRITE) && copy_from_user(buf, uarg, size))
		return -EFAULT;

	if (cmd == 0x40044518U) {
		u32 owner_id = 0;
		memcpy(&owner_id, buf, sizeof(owner_id));
		return hmos_xpm_set_owner(owner_id, 0, false);
	}
	if (cmd == 0x4004451fU) {
		u32 xpm_flags = 0;
		memcpy(&xpm_flags, buf, sizeof(xpm_flags));
		return hmos_xpm_set_owner(0, xpm_flags, true);
	}

	if (size > 0 && (_IOC_DIR(cmd) & _IOC_READ) && copy_to_user(uarg, buf, size))
		return -EFAULT;

	return 0;
}

static long hmos_dma_reclaim_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	unsigned int size = _IOC_SIZE(cmd);
	u8 buf[64];

	if (cmd == 0x5413U || cmd == 0x5401U)
		return -ENOTTY;

	if (!uarg)
		return -EINVAL;

	if (_IOC_TYPE(cmd) != 'b' || size > sizeof(buf))
		return -EOPNOTSUPP;

	memset(buf, 0, size);
	if (size > 0 && (_IOC_DIR(cmd) & _IOC_WRITE) && copy_from_user(buf, uarg, size))
		return -EFAULT;
	if (size > 0 && (_IOC_DIR(cmd) & _IOC_READ) && copy_to_user(uarg, buf, size))
		return -EFAULT;

	return 0;
}

static const struct file_operations hmos_dec_fops = {
	.owner          = THIS_MODULE,
	.unlocked_ioctl = hmos_dec_ioctl,
	.compat_ioctl   = hmos_dec_ioctl,
};

static const struct file_operations hmos_codesign_fops = {
	.owner          = THIS_MODULE,
	.unlocked_ioctl = hmos_codesign_ioctl,
	.compat_ioctl   = hmos_codesign_ioctl,
};

static const struct file_operations hmos_xpm_fops = {
	.owner          = THIS_MODULE,
	.unlocked_ioctl = hmos_xpm_ioctl,
	.compat_ioctl   = hmos_xpm_ioctl,
};

static const struct file_operations hmos_dma_reclaim_fops = {
	.owner          = THIS_MODULE,
	.unlocked_ioctl = hmos_dma_reclaim_ioctl,
	.compat_ioctl   = hmos_dma_reclaim_ioctl,
};

static struct miscdevice hmos_dec_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "dec",
	.fops  = &hmos_dec_fops,
	.mode  = 0666,
};

static struct miscdevice hmos_codesign_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "code_sign",
	.fops  = &hmos_codesign_fops,
	.mode  = 0666,
};

static struct miscdevice hmos_xpm_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "xpm",
	.fops  = &hmos_xpm_fops,
	.mode  = 0666,
};

static struct miscdevice hmos_dma_reclaim_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "dma_reclaim",
	.fops  = &hmos_dma_reclaim_fops,
	.mode  = 0666,
};

static bool dec_registered, codesign_registered, xpm_registered, dma_registered;

int hmos_compat_devs_init(void)
{
	int err;

	g_dec_slots = kvcalloc(MAX_DEC_POLICIES, sizeof(*g_dec_slots), GFP_KERNEL);
	if (!g_dec_slots)
		pr_warn("dec policy table alloc failed; continuing stateless\n");

	err = misc_register(&hmos_dec_dev);
	if (err == 0)
		dec_registered = true;
	else
		pr_warn("register /dev/dec failed ret=%d\n", err);

	err = misc_register(&hmos_codesign_dev);
	if (err == 0)
		codesign_registered = true;
	else
		pr_warn("register /dev/code_sign failed ret=%d\n", err);

	err = misc_register(&hmos_xpm_dev);
	if (err == 0)
		xpm_registered = true;
	else
		pr_warn("register /dev/xpm failed ret=%d\n", err);

	err = misc_register(&hmos_dma_reclaim_dev);
	if (err == 0)
		dma_registered = true;
	else
		pr_warn("register /dev/dma_reclaim failed ret=%d\n", err);

	pr_info("compat miscdevs ready: dec=%d code_sign=%d xpm=%d dma_reclaim=%d\n",
		dec_registered, codesign_registered, xpm_registered, dma_registered);
	return 0;
}

void hmos_compat_devs_exit(void)
{
	struct xpm_owner_node *node;
	struct hlist_node *tmp;
	int bkt;

	if (dma_registered) {
		misc_deregister(&hmos_dma_reclaim_dev);
		dma_registered = false;
	}
	if (xpm_registered) {
		misc_deregister(&hmos_xpm_dev);
		xpm_registered = false;
	}
	if (codesign_registered) {
		misc_deregister(&hmos_codesign_dev);
		codesign_registered = false;
	}
	if (dec_registered) {
		misc_deregister(&hmos_dec_dev);
		dec_registered = false;
	}
	hash_for_each_safe(g_xpm_owners, bkt, tmp, node, link) {
		hash_del(&node->link);
		kfree(node);
	}
	kvfree(g_dec_slots);
	g_dec_slots = NULL;
}
