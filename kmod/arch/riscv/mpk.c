// SPDX-License-Identifier: GPL-2.0
#include "mm/internal.h"
#include <linux/pkeys.h>

bool flux_mpk_range_has_pkey(unsigned long start, unsigned long len, int key,
			     unsigned long flags)
{
	unsigned long end, cursor = start;
	struct vm_area_struct *vma;
	bool valid = false;

	if (!len || check_add_overflow(start, len, &end))
		return false;
	mmap_read_lock(current->mm);
	while (cursor < end) {
		vma = vma_lookup(current->mm, cursor);
		if (!vma || vma_pkey(vma) != key ||
		    (vma->vm_flags & flags) != flags)
			goto out;
		cursor = min(end, vma->vm_end);
	}
	valid = true;
out:
	mmap_read_unlock(current->mm);
	return valid;
}

int flux_mpk_enable(struct flux_mm_ctx *ctx)
{
	if (!IS_ENABLED(CONFIG_RISCV_MPK))
		return -EOPNOTSUPP;
	WRITE_ONCE(ctx->mpk_enabled, true);
	return 0;
}

void flux_mpk_ctx_release(struct flux_mm_ctx *ctx)
{
}

int flux_mpk_validate_app_range(struct flux_mm_ctx *ctx, unsigned long arg)
{
	struct flux_mpk_range r;
	struct vm_area_struct *vma;
	unsigned long end, cursor;
	int ret = 0;

	if (!ctx->mpk_enabled)
		return -EACCES;
	if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
		return -EFAULT;
	if (check_add_overflow(r.start, r.len, &end))
		return -EINVAL;
	mutex_lock(flux_alias_mm_lock(current->mm));
	mmap_read_lock(current->mm);
	for (cursor = r.start; cursor < end; cursor = min(end, vma->vm_end)) {
		vma = vma_lookup(current->mm, cursor);
		if (!vma || (vma_pkey(vma) != FLUX_MPK_APP_PKEY &&
			     !flux_alias_range_has_pkey(vma, cursor,
							min(end, vma->vm_end),
							FLUX_MPK_APP_PKEY))) {
			ret = -EACCES;
			break;
		}
	}
	mmap_read_unlock(current->mm);
	mutex_unlock(flux_alias_mm_lock(current->mm));
	return ret;
}

int flux_uintr_signal_hook_init(void)
{
	return 0;
}

void flux_uintr_signal_hook_exit(void)
{
}

void flux_mpk_hook_exit(void)
{
}
