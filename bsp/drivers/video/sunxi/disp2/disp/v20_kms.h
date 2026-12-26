/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef V20_KMS_H
#define V20_KMS_H

#include <linux/types.h>

struct device;

#ifdef CONFIG_AW_DISP2_V20_KMS
#define V20_PAGE_SIZE (640 * 480 * 4)
#ifdef CONFIG_AW_DISP2_V20_KMS_ONLY
bool de_rtmx_v20_exclusive(void);
void v20_reclaim_logo(u32 scanout);
int v20_disp_set(u32 addr, u16 width, u16 height);
#else
int v20_disp_set(u32 addr);
u32 v20_fb_base(void);
#endif
void v20_kms_release(void);
int v20_kms_init(struct device *dev);
void v20_kms_vblank(void);
void v20_kms_stage(void);
void v20_kms_exit(void);
int v20_kms_suspend(void);
int v20_kms_resume(void);
bool de_rtmx_v20_readback(u32 *addr);
#endif

#endif
