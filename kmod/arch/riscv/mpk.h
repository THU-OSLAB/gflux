/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_RISCV_KMOD_MPK_H
#define _FLUX_RISCV_KMOD_MPK_H

#include <linux/types.h>
#define FLUX_MPK_KERNEL_PKEY 1
#define FLUX_MPK_APP_PKEY 2
#define FLUX_MPK_SHARED_PKEY 3
struct flux_mm_ctx;
bool flux_mpk_range_has_pkey(unsigned long start, unsigned long len, int key,
			    unsigned long flags);
int flux_mpk_enable(struct flux_mm_ctx *ctx);
void flux_mpk_ctx_release(struct flux_mm_ctx *ctx);
int flux_mpk_validate_app_range(struct flux_mm_ctx *ctx, unsigned long arg);
int flux_uintr_signal_hook_init(void);
void flux_uintr_signal_hook_exit(void);
void flux_mpk_hook_exit(void);
#endif
