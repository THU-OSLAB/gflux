/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_GUEST_REWRITE_H
#define _ASM_GFLUX_GUEST_REWRITE_H
#include <linux/types.h>

struct mm_struct;
int gflux_guest_rewrite_exec(void *address, unsigned long length);
int gflux_guest_invalidate_exec(void *address, unsigned long length, bool restore);
int gflux_guest_rewrite_clone(struct mm_struct *oldmm, struct mm_struct *mm);
void gflux_guest_rewrite_destroy(struct mm_struct *mm);
void gflux_guest_discard_exec(struct mm_struct *mm, unsigned long start, unsigned long end);
int gflux_guest_map_runtime(struct mm_struct *mm);
bool gflux_guest_rewrite_owned_range(unsigned long start, unsigned long end);
unsigned long gflux_guest_rewrite_copy_from_user(void *to, const void __user *from,
						unsigned long len);
unsigned long gflux_guest_rewrite_copy_to_user(void __user *to, const void *from,
					      unsigned long len);

#define GFLUX_REWRITE_SYSCALL_SLOTS 512
#define GFLUX_REWRITE_SIGRETURN_NOSTACK 0x220

#endif
