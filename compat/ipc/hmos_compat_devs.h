// SPDX-License-Identifier: GPL-2.0
/*
 * hmos_compat_devs.h
 * Non-Kirin-hardware HarmonyOS 7 compatibility miscdevices:
 *   /dev/dec, /dev/code_sign, /dev/xpm, /dev/dma_reclaim
 */
#ifndef _HMOS_COMPAT_DEVS_H
#define _HMOS_COMPAT_DEVS_H

int hmos_compat_devs_init(void);
void hmos_compat_devs_exit(void);

#endif /* _HMOS_COMPAT_DEVS_H */
