/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_GUEST_MM_H
#define _ASM_GFLUX_GUEST_MM_H

#include <linux/types.h>
struct mm_struct;

int gflux_guest_mm_init(struct mm_struct *mm);
void gflux_guest_mm_release(struct mm_struct *mm);
int gflux_guest_mm_switch(struct mm_struct *mm);
int gflux_guest_mm_sync(struct mm_struct *mm, unsigned long address, unsigned long pages);
int gflux_guest_mm_reserve(struct mm_struct *mm, unsigned long address, unsigned long length);
int gflux_guest_mm_invalidate(struct mm_struct *mm, unsigned long start, unsigned long end);

#endif
