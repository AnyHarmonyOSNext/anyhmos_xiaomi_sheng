/* SPDX-License-Identifier: GPL-2.0 */
/*
 * access_tokenid.h
 *
 * Copyright (C) 2022-2023 Huawei Technologies Co., Ltd. All rights reserved.
 * Extended for HarmonyOS 7 (GEM-W00 130) UserId & SPM ioctls on GKI 5.15.
 */

#ifndef _ACCESS_TOKEN_ID_H
#define _ACCESS_TOKEN_ID_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define	ACCESS_TOKEN_ID_IOCTL_BASE	'A'
#define MAX_PERM_GROUP_NUM 64

enum {
	GET_TOKEN_ID = 1,
	SET_TOKEN_ID,
	GET_FTOKEN_ID,
	SET_FTOKEN_ID,
	ADD_PERMISSIONS,
	REMOVE_PERMISSIONS,
	GET_PERMISSION,
	SET_PERMISSION,
	GET_PARENT_TOKEN_ID = 0x09,
	SET_USER_ID = 0x0c,
	GET_USER_ID = 0x0d,
	SPM_ADD_ENTRIES = 0x10,
	SPM_SET_ENTRIES = 0x11,
	SPM_GET_ENTRY = 0x12,
	SPM_INC_UID_REFCNT = 0x13,
	SPM_UPDATE_UID_REFCNT = 0x14,
	SPM_GET_UID_REFCNT = 0x15,
	SPM_UPDATE_TOKENID_REFCNT = 0x16,
	SPM_GET_TOKENID_REFCNT = 0x17,
	SPM_CLEAR_SPAWNID_REFCNT = 0x18,
	SPM_GET_VERSION = 0x19,
	ACCESS_TOKENID_MAX_NR
};

typedef struct {
	unsigned int token_uniqueid : 20;
	unsigned int res : 5;
	unsigned int render_flag : 1;
	unsigned int dlp_flag : 1;
	unsigned int type : 2;
	unsigned int version : 3;
} access_tokenid_inner;

typedef struct {
	uint32_t token;
	uint32_t op_code;
	bool is_granted;
} ioctl_set_get_perm_data;

typedef struct {
	uint32_t token;
	uint32_t perm[MAX_PERM_GROUP_NUM];
} ioctl_add_perm_data;

struct token_perm_node {
	ioctl_add_perm_data perm_data;
	struct token_perm_node *left;
	struct token_perm_node *right;
};

#define	ACCESS_TOKENID_GET_TOKENID \
	_IOR(ACCESS_TOKEN_ID_IOCTL_BASE, GET_TOKEN_ID, unsigned long long)
#define	ACCESS_TOKENID_SET_TOKENID \
	_IOW(ACCESS_TOKEN_ID_IOCTL_BASE, SET_TOKEN_ID, unsigned long long)
#define	ACCESS_TOKENID_GET_FTOKENID \
	_IOR(ACCESS_TOKEN_ID_IOCTL_BASE, GET_FTOKEN_ID, unsigned long long)
#define	ACCESS_TOKENID_SET_FTOKENID \
	_IOW(ACCESS_TOKEN_ID_IOCTL_BASE, SET_FTOKEN_ID, unsigned long long)
#define	ACCESS_TOKENID_ADD_PERMISSIONS \
	_IOW(ACCESS_TOKEN_ID_IOCTL_BASE, ADD_PERMISSIONS, ioctl_add_perm_data)
#define	ACCESS_TOKENID_REMOVE_PERMISSIONS \
	_IOW(ACCESS_TOKEN_ID_IOCTL_BASE, REMOVE_PERMISSIONS, uint32_t)
#define	ACCESS_TOKENID_GET_PERMISSION \
	_IOW(ACCESS_TOKEN_ID_IOCTL_BASE, GET_PERMISSION, ioctl_set_get_perm_data)
#define	ACCESS_TOKENID_SET_PERMISSION \
	_IOW(ACCESS_TOKEN_ID_IOCTL_BASE, SET_PERMISSION, ioctl_set_get_perm_data)

#define ACCESS_TOKENID_GET_PARENT_TOKENID 0x80104109U
#define ACCESS_TOKENID_SET_USER_ID        0x4004410cU
#define ACCESS_TOKENID_GET_USER_ID        0x8004410dU
#define ACCESS_TOKENID_SPM_ADD_ENTRIES    0xc0084110U
#define ACCESS_TOKENID_SPM_SET_ENTRIES    0xc0084111U
#define ACCESS_TOKENID_SPM_GET_ENTRY      0x80d84112U
#define ACCESS_TOKENID_SPM_INC_UID_REF    0x40044113U
#define ACCESS_TOKENID_SPM_UPD_UID_REF    0x400c4114U
#define ACCESS_TOKENID_SPM_GET_UID_REF    0x80104115U
#define ACCESS_TOKENID_SPM_UPD_TOK_REF    0x400c4116U
#define ACCESS_TOKENID_SPM_GET_TOK_REF    0x80104117U
#define ACCESS_TOKENID_SPM_CLR_SPAWN_REF  0x40044118U
#define ACCESS_TOKENID_SPM_GET_VERSION    0x80044119U

#endif /* _ACCESS_TOKEN_ID_H */
