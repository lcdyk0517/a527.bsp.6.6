/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef A133_KMS_H
#define A133_KMS_H

#include <linux/types.h>

struct device;

#ifdef CONFIG_AW_DISP2_A133_KMS
/* Only used by the V20 boot GUI handoff and the old fbdev test path. */
#define A133_LEGACY_PAGE_SIZE (640 * 480 * 4)
#ifdef CONFIG_AW_DISP2_A133_KMS_ONLY
bool de_rtmx_a133_exclusive(void);
void a133_reclaim_logo(u32 scanout);
int a133_disp_set(u32 addr, u16 width, u16 height);
#else
int a133_disp_set(u32 addr);
u32 a133_fb_base(void);
#endif
void a133_kms_release(void);
int a133_kms_init(struct device *dev);
void a133_kms_vblank(void);
void a133_kms_stage(void);
void a133_kms_exit(void);
int a133_kms_suspend(void);
int a133_kms_resume(void);
bool de_rtmx_a133_readback(u32 *addr);
#endif

#endif
