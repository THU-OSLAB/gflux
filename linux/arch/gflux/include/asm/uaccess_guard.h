/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_UACCESS_GUARD_H
#define _ASM_GFLUX_UACCESS_GUARD_H

#include <linux/types.h>

struct mm_struct;
struct srcu_struct;
struct gflux_uaccess_guard {
	struct srcu_struct *srcu;
	int index;
};
int gflux_uaccess_init(struct mm_struct *mm);
void gflux_uaccess_destroy(struct mm_struct *mm);
void gflux_uaccess_drain(struct mm_struct *mm);
bool gflux_uaccess_begin(const void __user *addr, unsigned long len,
			      struct gflux_uaccess_guard *guard);
void gflux_uaccess_end(struct gflux_uaccess_guard *guard);
enum gflux_uaccess_op {
	GFLUX_UACCESS_READ,
	GFLUX_UACCESS_WRITE,
	GFLUX_UACCESS_CLEAR,
};
unsigned long gflux_uaccess_retry(void *kernel, void __user *user,
				      unsigned long len, enum gflux_uaccess_op op);

/* Snapshot only: actual copies must hold a guard until their last access.
 * Applies to both MPK and non-MPK builds: runtime holes and rewrite exclusion
 * remain protected even when hardware domain isolation is disabled.
 */
bool gflux_uaccess_range_allowed(const void __user *addr, unsigned long len);

#endif /* _ASM_GFLUX_UACCESS_GUARD_H */
