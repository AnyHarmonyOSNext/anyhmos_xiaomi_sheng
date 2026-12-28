// SPDX-License-Identifier: GPL-2.0
/*
 * access_tokenid.c
 *
 * Copyright (C) 2022-2023 Huawei Technologies Co., Ltd. All rights reserved.
 *
 */

#define pr_fmt(fmt) "access_token_id: " fmt

#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/rwlock.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include "access_tokenid.h"
#include "ace5_tokens.h"
#define NWEBSPAWN_UID KUIDT_INIT(3081)

DEFINE_RWLOCK(token_rwlock);
#define ACCESS_TOKEN_UID KUIDT_INIT(3020)
#define MAX_NODE_NUM 500
#define MAX_EXT_TABLE_NUM 2048
#define UINT32_T_BITS 32

struct hmos_userid_node {
	pid_t tgid;
	u32 user_id;
	struct hlist_node link;
};

struct hmos_ref_node {
	u32 key;
	u32 refcnt;
	struct hlist_node link;
};

struct hmos_spm_entry_node {
	u32 key;
	u8 data[216];
	struct hlist_node link;
};

static DEFINE_HASHTABLE(g_userid_table, 8);
static DEFINE_HASHTABLE(g_uid_ref_table, 8);
static DEFINE_HASHTABLE(g_tok_ref_table, 8);
static DEFINE_HASHTABLE(g_spm_entry_table, 8);
static unsigned int g_userid_count, g_uid_ref_count, g_tok_ref_count;
static DEFINE_RWLOCK(g_ext_lock);

static int ext_set_userid(u32 user_id)
{
	struct hmos_userid_node *n, *fresh = NULL;
	pid_t tgid = task_tgid_nr(current);
	unsigned long flags;
	int ret = 0;

	write_lock_irqsave(&g_ext_lock, flags);
	hash_for_each_possible(g_userid_table, n, link, (unsigned long)tgid) {
		if (n->tgid == tgid) {
			n->user_id = user_id;
			write_unlock_irqrestore(&g_ext_lock, flags);
			return 0;
		}
	}
	if (g_userid_count >= MAX_EXT_TABLE_NUM) {
		write_unlock_irqrestore(&g_ext_lock, flags);
		return -ENOSPC;
	}
	write_unlock_irqrestore(&g_ext_lock, flags);

	fresh = kzalloc(sizeof(*fresh), GFP_KERNEL);
	if (!fresh)
		return -ENOMEM;

	write_lock_irqsave(&g_ext_lock, flags);
	hash_for_each_possible(g_userid_table, n, link, (unsigned long)tgid) {
		if (n->tgid == tgid) {
			n->user_id = user_id;
			write_unlock_irqrestore(&g_ext_lock, flags);
			kfree(fresh);
			return 0;
		}
	}
	if (g_userid_count >= MAX_EXT_TABLE_NUM) {
		ret = -ENOSPC;
		write_unlock_irqrestore(&g_ext_lock, flags);
		kfree(fresh);
		return ret;
	}
	fresh->tgid = tgid;
	fresh->user_id = user_id;
	hash_add(g_userid_table, &fresh->link, (unsigned long)tgid);
	g_userid_count++;
	write_unlock_irqrestore(&g_ext_lock, flags);
	return 0;
}

static u32 ext_get_userid(void)
{
	struct hmos_userid_node *n;
	pid_t tgid = task_tgid_nr(current);
	unsigned long flags;
	u32 val = 0;

	read_lock_irqsave(&g_ext_lock, flags);
	hash_for_each_possible(g_userid_table, n, link, (unsigned long)tgid) {
		if (n->tgid == tgid) {
			val = n->user_id;
			break;
		}
	}
	read_unlock_irqrestore(&g_ext_lock, flags);
	return val;
}

static int ext_update_ref(struct hlist_head *tbl, unsigned int *cnt,
			  u32 key, int delta, u32 *out_ref)
{
	struct hmos_ref_node *n, *fresh = NULL;
	unsigned long flags;
	struct hlist_head *head = &tbl[hash_min((unsigned long)key, 8)];

	write_lock_irqsave(&g_ext_lock, flags);
	hlist_for_each_entry(n, head, link) {
		if (n->key == key) {
			if (delta > 0)
				n->refcnt += (u32)delta;
			else if (n->refcnt > (u32)(-delta))
				n->refcnt -= (u32)(-delta);
			else
				n->refcnt = 0;
			if (out_ref)
				*out_ref = n->refcnt;
			write_unlock_irqrestore(&g_ext_lock, flags);
			return 0;
		}
	}
	if (delta <= 0) {
		if (out_ref)
			*out_ref = 0;
		write_unlock_irqrestore(&g_ext_lock, flags);
		return 0;
	}
	if (*cnt >= MAX_EXT_TABLE_NUM) {
		write_unlock_irqrestore(&g_ext_lock, flags);
		return -ENOSPC;
	}
	write_unlock_irqrestore(&g_ext_lock, flags);

	fresh = kzalloc(sizeof(*fresh), GFP_KERNEL);
	if (!fresh)
		return -ENOMEM;

	write_lock_irqsave(&g_ext_lock, flags);
	hlist_for_each_entry(n, head, link) {
		if (n->key == key) {
			n->refcnt += (u32)delta;
			if (out_ref)
				*out_ref = n->refcnt;
			write_unlock_irqrestore(&g_ext_lock, flags);
			kfree(fresh);
			return 0;
		}
	}
	if (*cnt >= MAX_EXT_TABLE_NUM) {
		write_unlock_irqrestore(&g_ext_lock, flags);
		kfree(fresh);
		return -ENOSPC;
	}
	fresh->key = key;
	fresh->refcnt = (u32)delta;
	hlist_add_head(&fresh->link, head);
	(*cnt)++;
	if (out_ref)
		*out_ref = fresh->refcnt;
	write_unlock_irqrestore(&g_ext_lock, flags);
	return 0;
}

static u32 ext_get_ref(struct hlist_head *tbl, u32 key)
{
	struct hmos_ref_node *n;
	unsigned long flags;
	u32 val = 0;
	struct hlist_head *head = &tbl[hash_min((unsigned long)key, 8)];

	read_lock_irqsave(&g_ext_lock, flags);
	hlist_for_each_entry(n, head, link) {
		if (n->key == key) {
			val = n->refcnt;
			break;
		}
	}
	read_unlock_irqrestore(&g_ext_lock, flags);
	return val;
}

static long access_tokenid_ext_ioctl(unsigned int cmd, void __user *uarg)
{
	switch (cmd) {
	case ACCESS_TOKENID_GET_PARENT_TOKENID: {
		u64 out[2] = { ace5_task_token(current, false), 0 };
		return copy_to_user(uarg, out, sizeof(out)) ? -EFAULT : 0;
	}
	case ACCESS_TOKENID_SET_USER_ID: {
		u32 uid = 0;
		if (copy_from_user(&uid, uarg, sizeof(uid)))
			return -EFAULT;
		return ext_set_userid(uid);
	}
	case ACCESS_TOKENID_GET_USER_ID: {
		u32 uid = ext_get_userid();
		return copy_to_user(uarg, &uid, sizeof(uid)) ? -EFAULT : 0;
	}
	case ACCESS_TOKENID_SPM_ADD_ENTRIES:
	case ACCESS_TOKENID_SPM_SET_ENTRIES: {
		u64 hdr[2] = { 0 };
		if (copy_from_user(hdr, uarg, 8))
			return -EFAULT;
		return 0;
	}
	case ACCESS_TOKENID_SPM_GET_ENTRY: {
		struct hmos_spm_entry_node *n;
		u8 buf[216];
		u32 key = 0;
		unsigned long flags;

		memset(buf, 0, sizeof(buf));
		if (copy_from_user(&key, uarg, sizeof(key)))
			return -EFAULT;
		read_lock_irqsave(&g_ext_lock, flags);
		hash_for_each_possible(g_spm_entry_table, n, link, (unsigned long)key) {
			if (n->key == key) {
				memcpy(buf, n->data, sizeof(buf));
				break;
			}
		}
		read_unlock_irqrestore(&g_ext_lock, flags);
		return copy_to_user(uarg, buf, sizeof(buf)) ? -EFAULT : 0;
	}
	case ACCESS_TOKENID_SPM_INC_UID_REF: {
		u32 uid = 0;
		if (copy_from_user(&uid, uarg, sizeof(uid)))
			return -EFAULT;
		return ext_update_ref(g_uid_ref_table, &g_uid_ref_count, uid, 1, NULL);
	}
	case ACCESS_TOKENID_SPM_UPD_UID_REF: {
		u32 req[3] = { 0 };
		int delta;
		if (copy_from_user(req, uarg, sizeof(req)))
			return -EFAULT;
		delta = (req[0] == 1) ? 1 : -1;
		return ext_update_ref(g_uid_ref_table, &g_uid_ref_count, req[1], delta, NULL);
	}
	case ACCESS_TOKENID_SPM_GET_UID_REF: {
		u32 out[4] = { 0 };
		if (copy_from_user(&out[0], uarg, sizeof(out[0])))
			return -EFAULT;
		out[1] = ext_get_ref(g_uid_ref_table, out[0]);
		return copy_to_user(uarg, out, sizeof(out)) ? -EFAULT : 0;
	}
	case ACCESS_TOKENID_SPM_UPD_TOK_REF: {
		u32 req[3] = { 0 };
		int delta;
		if (copy_from_user(req, uarg, sizeof(req)))
			return -EFAULT;
		delta = (req[0] == 1) ? 1 : -1;
		return ext_update_ref(g_tok_ref_table, &g_tok_ref_count, req[1], delta, NULL);
	}
	case ACCESS_TOKENID_SPM_GET_TOK_REF: {
		u32 out[4] = { 0 };
		if (copy_from_user(&out[0], uarg, sizeof(out[0])))
			return -EFAULT;
		out[1] = ext_get_ref(g_tok_ref_table, out[0]);
		return copy_to_user(uarg, out, sizeof(out)) ? -EFAULT : 0;
	}
	case ACCESS_TOKENID_SPM_CLR_SPAWN_REF: {
		u32 spawn_id = 0;
		if (copy_from_user(&spawn_id, uarg, sizeof(spawn_id)))
			return -EFAULT;
		return 0;
	}
	case ACCESS_TOKENID_SPM_GET_VERSION: {
		u32 ver = 1;
		return copy_to_user(uarg, &ver, sizeof(ver)) ? -EFAULT : 0;
	}
	default:
		return -ENOIOCTLCMD;
	}
}

static struct kmem_cache *g_cache = NULL;
static struct token_perm_node *g_token_perm_root = NULL;
static size_t g_total_node_num = 0;

int access_tokenid_get_tokenid(struct file *file, void __user *uarg)
{
	u64 token = ace5_task_token(current, false);
	return copy_to_user(uarg, &token, sizeof(token)) ? -EFAULT : 0;
}

static bool check_permission_for_set_tokenid(struct file *file, unsigned long long tokenid)
{
	kuid_t uid = current_uid();
	struct inode *inode = file->f_inode;
	access_tokenid_inner *tokenid_inner = (access_tokenid_inner *)&tokenid;

	if (inode == NULL) {
		pr_err("%s: file inode is null\n", __func__);
		return false;
	}

	if (uid_eq(uid, GLOBAL_ROOT_UID) ||
	    uid_eq(uid, inode->i_uid)) {
		return true;
	} else if (uid_eq(uid, NWEBSPAWN_UID) && (tokenid_inner->render_flag == 1)) {
		return true;
	}

	return false;
}

int access_tokenid_set_tokenid(struct file *file, void __user *uarg)
{
	unsigned long long tmp = 0;

	if (copy_from_user(&tmp, uarg, sizeof(tmp)))
		return -EFAULT;

	if (!check_permission_for_set_tokenid(file, tmp))
		return -EPERM;

	return ace5_set_task_token(current, tmp, false);
}

static bool check_permission_for_ftokenid(struct file *file)
{
	int i;
	struct group_info *group_info;
	kuid_t uid = current_uid();
	struct inode *inode = file->f_inode;

	if (inode == NULL) {
		pr_err("%s: file inode is null\n", __func__);
		return false;
	}

	if (uid_eq(uid, GLOBAL_ROOT_UID))
		return true;

	group_info = get_current_groups();
	for (i = 0; i < group_info->ngroups; i++) {
		kgid_t gid = group_info->gid[i];

		if (gid_eq(gid, inode->i_gid)) {
			put_group_info(group_info);
			return true;
		}
	}

	put_group_info(group_info);
	return false;
}

int access_tokenid_get_ftokenid(struct file *file, void __user *uarg)
{
	if (!check_permission_for_ftokenid(file))
		return -EPERM;

	u64 token = ace5_task_token(current, true);
	return copy_to_user(uarg, &token, sizeof(token)) ? -EFAULT : 0;
}

int access_tokenid_set_ftokenid(struct file *file, void __user *uarg)
{
	unsigned long long tmp = 0;

	if (!check_permission_for_ftokenid(file))
		return -EPERM;

	if (copy_from_user(&tmp, uarg, sizeof(tmp)))
		return -EFAULT;

	return ace5_set_task_token(current, tmp, true);
}

static bool check_permission_for_set_token_permission(void)
{
	kuid_t uid = current_uid();
	return uid_eq(uid, ACCESS_TOKEN_UID) || uid_eq(uid, GLOBAL_ROOT_UID);
}

static void add_node_to_left_tree_tail(struct token_perm_node *root_node, struct token_perm_node *node)
{
	if ((root_node == NULL) || (node == NULL))
		return;

	struct token_perm_node *current_node = root_node;
	while (true) {
		if (current_node->left == NULL) {
			current_node->left = node;
			break;
		}
		current_node = current_node->left;
	}
}

static void find_node_by_token(struct token_perm_node *root_node, uint32_t token,
	struct token_perm_node **target_node, struct token_perm_node **parent_node)
{
	*target_node = NULL;
	*parent_node = NULL;
	struct token_perm_node *current_node = root_node;
	while (current_node != NULL) {
		if (current_node->perm_data.token == token) {
			*target_node = current_node;
			break;
		}
		*parent_node = current_node;
		if (current_node->perm_data.token > token) {
			current_node = current_node->left;
		} else {
			current_node = current_node->right;
		}
	}
}

static int add_node_to_tree(struct token_perm_node **root_node, struct token_perm_node *node)
{
	if (root_node == NULL) {
		pr_err("%s: invalid root_node.\n", __func__);
		return -EINVAL;
	}
	struct token_perm_node *target_node = NULL;
	struct token_perm_node *parent_node = NULL;
	find_node_by_token(*root_node, node->perm_data.token, &target_node, &parent_node);
	if (target_node != NULL) {
		target_node->perm_data = node->perm_data;
		return 0;
	}
	if (g_total_node_num >= MAX_NODE_NUM) {
		pr_err("%s: the number of token nodes is exceeded.\n", __func__);
		return -EDQUOT;
	}
	if (parent_node == NULL) {
		*root_node = node;
	} else if (parent_node->perm_data.token > node->perm_data.token) {
		parent_node->left = node;
	} else {
		parent_node->right = node;
	}
	g_total_node_num++;
	return 1;
}

static struct token_perm_node *remove_node_by_token(struct token_perm_node **root_node, uint32_t token)
{
	if (root_node == NULL) {
		pr_err("%s: invalid root_node.\n", __func__);
		return NULL;
	}
	struct token_perm_node *target_node = NULL;
	struct token_perm_node *parent_node = NULL;
	find_node_by_token(*root_node, token, &target_node, &parent_node);
	if (target_node == NULL) {
		pr_err("%s: target token to be removed not found.\n", __func__);
		return NULL;
	}

	struct token_perm_node **new_node_addr = NULL;
	if (parent_node == NULL) {
		new_node_addr = root_node;
	} else if (parent_node->perm_data.token > token) {
		new_node_addr = &(parent_node->left);
	} else {
		new_node_addr = &(parent_node->right);
	}
	if (target_node->right != NULL) {
		*new_node_addr = target_node->right;
		add_node_to_left_tree_tail(target_node->right, target_node->left);
	} else {
		*new_node_addr = target_node->left;
	}
	g_total_node_num--;
	return target_node;
}

int access_tokenid_add_permission(struct file *file, void __user *uarg)
{
	if (!check_permission_for_set_token_permission())
		return -EPERM;

	struct token_perm_node *node = kmem_cache_zalloc(g_cache, GFP_KERNEL);
	if (node == NULL)
		return -ENOMEM;
	if (copy_from_user(&(node->perm_data), uarg, sizeof(ioctl_add_perm_data))) {
		kmem_cache_free(g_cache, node);
		return -EFAULT;
	}

	write_lock(&token_rwlock);
	int ret = add_node_to_tree(&g_token_perm_root, node);
	write_unlock(&token_rwlock);
	if (ret <= 0) {
		kmem_cache_free(g_cache, node);
		return ret;
	}
	return 0;
}

int access_tokenid_remove_permission(struct file *file, void __user *uarg)
{
	if (!check_permission_for_set_token_permission())
		return -EPERM;

	uint32_t token = 0;
	if (copy_from_user(&token, uarg, sizeof(token)))
		return -EFAULT;

	write_lock(&token_rwlock);
	struct token_perm_node *target_node = remove_node_by_token(&g_token_perm_root, token);
	if (target_node != NULL)
		kmem_cache_free(g_cache, target_node);
	write_unlock(&token_rwlock);

	return 0;
}

int access_tokenid_set_permission(struct file *file, void __user *uarg)
{
	if (!check_permission_for_set_token_permission())
		return -EPERM;

	ioctl_set_get_perm_data set_perm_data;
	if (copy_from_user(&set_perm_data, uarg, sizeof(set_perm_data)))
		return -EFAULT;

	uint32_t idx = set_perm_data.op_code / UINT32_T_BITS;
	if (idx >= MAX_PERM_GROUP_NUM) {
		pr_err("%s: invalid op_code.\n", __func__);
		return -EINVAL;
	}

	struct token_perm_node *target_node = NULL;
	struct token_perm_node *parent_node = NULL;
	write_lock(&token_rwlock);
	find_node_by_token(g_token_perm_root, set_perm_data.token, &target_node, &parent_node);
	if (target_node == NULL) {
		write_unlock(&token_rwlock);
		pr_err("%s: token not found.\n", __func__);
		return -ENODATA;
	}
	uint32_t bit_idx = set_perm_data.op_code % UINT32_T_BITS;
	if (set_perm_data.is_granted) {
		target_node->perm_data.perm[idx] |= (uint32_t)0x01 << bit_idx;
	} else {
		target_node->perm_data.perm[idx] &= ~((uint32_t)0x01 << bit_idx);
	}
	write_unlock(&token_rwlock);
	return 0;
}

int access_tokenid_get_permission(struct file *file, void __user *uarg)
{
	ioctl_set_get_perm_data get_perm_data;
	if (copy_from_user(&get_perm_data, uarg, sizeof(get_perm_data)))
		return -EFAULT;

	uint32_t idx = get_perm_data.op_code / UINT32_T_BITS;
	if (idx >= MAX_PERM_GROUP_NUM) {
		pr_err("%s: invalid op_code.\n", __func__);
		return -EINVAL;
	}

	struct token_perm_node *target_node = NULL;
	struct token_perm_node *parent_node = NULL;
	read_lock(&token_rwlock);
	find_node_by_token(g_token_perm_root, get_perm_data.token, &target_node, &parent_node);
	if (target_node == NULL) {
		read_unlock(&token_rwlock);
		return -ENODATA;
	}

	uint32_t bit_idx = get_perm_data.op_code % UINT32_T_BITS;
	int ret = (target_node->perm_data.perm[idx] & ((uint32_t)0x01 << bit_idx)) >> bit_idx;
	read_unlock(&token_rwlock);
	return ret;
}

static long access_tokenid_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	void __user *uarg = (void __user *)arg;

	/* Suppress harmless musl/stdio tty probes (TIOCGWINSZ / TCGETS). */
	if (cmd == 0x5413U || cmd == 0x5401U)
		return -ENOTTY;

	if (uarg == NULL) {
		pr_err("%s: invalid user uarg\n", __func__);
		return -EINVAL;
	}
	long ret;
	switch (cmd) {
		case ACCESS_TOKENID_GET_TOKENID:
			ret = access_tokenid_get_tokenid(file, uarg);
			break;
		case ACCESS_TOKENID_SET_TOKENID:
			ret = access_tokenid_set_tokenid(file, uarg);
			break;
		case ACCESS_TOKENID_GET_FTOKENID:
			ret = access_tokenid_get_ftokenid(file, uarg);
			break;
		case ACCESS_TOKENID_SET_FTOKENID:
			ret = access_tokenid_set_ftokenid(file, uarg);
			break;
		case ACCESS_TOKENID_ADD_PERMISSIONS:
			ret = access_tokenid_add_permission(file, uarg);
			break;
		case ACCESS_TOKENID_REMOVE_PERMISSIONS:
			ret = access_tokenid_remove_permission(file, uarg);
			break;
		case ACCESS_TOKENID_GET_PERMISSION:
			ret = access_tokenid_get_permission(file, uarg);
			break;
		case ACCESS_TOKENID_SET_PERMISSION:
			ret = access_tokenid_set_permission(file, uarg);
			break;
		default:
			ret = access_tokenid_ext_ioctl(cmd, uarg);
			if (ret == -ENOIOCTLCMD) {
				pr_err("%s: access tokenid cmd error, cmd:%u\n", __func__, cmd);
				ret = -EOPNOTSUPP;
			}
	}

	return ret;
}

static const struct file_operations access_tokenid_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= access_tokenid_ioctl,
	.compat_ioctl	= access_tokenid_ioctl,
};

static struct miscdevice access_tokenid_device = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "access_token_id",
	.fops	= &access_tokenid_fops,
	.mode = 0666,
};

int ace5_token_device_init(void)
{
	int err;

	err = misc_register(&access_tokenid_device);
	if (err < 0) {
		pr_err("access_tokenid register failed\n");
		return err;
	}

	g_cache = kmem_cache_create("access_token_node", sizeof(struct token_perm_node), 0, SLAB_HWCACHE_ALIGN, NULL);
	if (g_cache == NULL) {
		pr_err("access_tokenid kmem_cache create failed\n");
		misc_deregister(&access_tokenid_device);
		return -ENOMEM;
	}
	pr_info("access_tokenid init success\n");
	return 0;
}

void ace5_token_device_exit(void)
{
	struct hmos_userid_node *un;
	struct hmos_ref_node *rn;
	struct hmos_spm_entry_node *sn;
	struct hlist_node *tmp;
	int bkt;

	misc_deregister(&access_tokenid_device);
	while (g_token_perm_root) {
		struct token_perm_node *node = remove_node_by_token(&g_token_perm_root, g_token_perm_root->perm_data.token);
		kmem_cache_free(g_cache, node);
	}
	kmem_cache_destroy(g_cache);
	hash_for_each_safe(g_userid_table, bkt, tmp, un, link) { hash_del(&un->link); kfree(un); }
	hash_for_each_safe(g_uid_ref_table, bkt, tmp, rn, link) { hash_del(&rn->link); kfree(rn); }
	hash_for_each_safe(g_tok_ref_table, bkt, tmp, rn, link) { hash_del(&rn->link); kfree(rn); }
	hash_for_each_safe(g_spm_entry_table, bkt, tmp, sn, link) { hash_del(&sn->link); kfree(sn); }
}

/* module entry points */

