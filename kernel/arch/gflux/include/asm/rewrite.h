/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_REWRITE_H
#define _ASM_GFLUX_REWRITE_H
#include <linux/types.h>

struct mm_struct;
struct pt_regs;
struct gflux_rewrite_state;
/* Immutable for the duration of publication. NULL bitmap means all pages
 * passed direct-execution admission; set bits retain NX and use XOL.
 */
struct gflux_exec_policy {
	unsigned long start, end;
	unsigned long *xol;
};
int gflux_rewrite_init(void);
long gflux_exec_mprotect(unsigned long start, size_t len, unsigned long prot);
bool gflux_rewrite_exception(struct pt_regs *regs);
bool gflux_exec_bytes_safe(const u8 *code, size_t length);
int gflux_rewrite_exec(void *address, unsigned long length, struct gflux_exec_policy *policy);
int gflux_rewrite_image_prepare(u8 *code, unsigned long address, unsigned long length,
				struct gflux_rewrite_state **prepared, struct gflux_exec_policy *policy);
void gflux_rewrite_image_finish(struct mm_struct *mm,
			       struct gflux_rewrite_state *prepared, bool publish);
int gflux_invalidate_exec(void *address, unsigned long length, bool restore);
int gflux_rewrite_clone(struct mm_struct *oldmm, struct mm_struct *mm);
void gflux_rewrite_destroy(struct mm_struct *mm);
void gflux_discard_exec(struct mm_struct *mm, unsigned long start, unsigned long end);
int gflux_map_runtime(struct mm_struct *mm);
bool gflux_rewrite_owned_range(unsigned long start, unsigned long end);
unsigned long gflux_rewrite_copy_from_user(void *to, const void __user *from,
						unsigned long len);
unsigned long gflux_rewrite_copy_to_user(void __user *to, const void *from,
					      unsigned long len);

#define GFLUX_REWRITE_SYSCALL_SLOTS 512
#define GFLUX_REWRITE_SIGRETURN_NOSTACK 0x220

#endif
