// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) "mpk_uaccess: " fmt

#include <linux/errno.h>
#include <linux/export.h>
#include <linux/overflow.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <asm/barrier.h>
#include <asm/unistd.h>
#include <asm/host_dev.h>
#include <asm/mpk_uaccess.h>
#include <asm/processor.h>
#ifdef CONFIG_GFLUX_EXECUTABLE
#include <asm/guest_mm.h>
#include <linux/srcu.h>
#include <linux/uaccess.h>
#include <asm/guest_rewrite.h>

int gflux_guest_uaccess_init(struct mm_struct *mm)
{
	struct srcu_struct *srcu = kzalloc(sizeof(*srcu), GFP_KERNEL);
	int error;

	/* The native admission hook currently covers Linux's slow GUP path. */
	BUILD_BUG_ON(IS_ENABLED(CONFIG_HAVE_FAST_GUP));
	if (!srcu)
		return -ENOMEM;
	error = init_srcu_struct(srcu);
	if (error) {
		kfree(srcu);
		return error;
	}
	mm->context.guest_uaccess = srcu;
	return 0;
}

void gflux_guest_uaccess_destroy(struct mm_struct *mm)
{
	struct srcu_struct *srcu = mm->context.guest_uaccess;

	if (!srcu)
		return;
	/* exit_mmap has no users left; init failure also has no readers.
	 * Cleanup can sleep, so it must normally precede final mmdrop.
	 */
	cleanup_srcu_struct(srcu);
	mm->context.guest_uaccess = NULL;
	kfree(srcu);
}

void gflux_guest_uaccess_drain(struct mm_struct *mm)
{
	lockdep_assert_held(&mm->context.host_rewrite_mutex);
	BUG_ON(!mm->context.guest_uaccess);
	synchronize_srcu(mm->context.guest_uaccess);
}

bool gflux_guest_uaccess_begin(const void __user *addr, unsigned long len,
			      struct gflux_uaccess_guard *guard)
{
	struct mm_struct *mm = current->mm;

	guard->srcu = mm ? mm->context.guest_uaccess : NULL;
	if (guard->srcu)
		guard->index = srcu_read_lock(guard->srcu);
	/* Register before checking admission: publication then a grace period
	 * must cover a reader preempted between this check and its memory access.
	 */
	if (gflux_mpk_uaccess_range_ok(addr, len))
		return true;
	gflux_guest_uaccess_end(guard);
	return false;
}

void gflux_guest_uaccess_end(struct gflux_uaccess_guard *guard)
{
	if (guard->srcu)
		srcu_read_unlock(guard->srcu, guard->index);
}
EXPORT_SYMBOL(gflux_guest_uaccess_begin);
EXPORT_SYMBOL(gflux_guest_uaccess_end);

static bool guest_rewrite_copy_allowed(const void __user *address, unsigned long len)
{
	unsigned long start = (unsigned long)address;

	return gflux_guest_data_range_valid(start, len) &&
		gflux_guest_rewrite_owned_range(start, start + len);
}

/* Only these explicit backend copies bypass the published exclusion. An
 * unrelated callback running in the owner's task must use normal uaccess.
 */
unsigned long gflux_guest_rewrite_copy_from_user(void *to, const void __user *from,
						unsigned long len)
{
	if (!len)
		return 0;
	if (!guest_rewrite_copy_allowed(from, len))
		return len;
	return copy_user_generic(to, (__force void *)from, len);
}

unsigned long gflux_guest_rewrite_copy_to_user(void __user *to, const void *from,
					      unsigned long len)
{
	if (!len)
		return 0;
	if (!guest_rewrite_copy_allowed(to, len))
		return len;
	return copy_user_generic((__force void *)to, from, len);
}
#endif

#ifndef CONFIG_GFLUX_EXECUTABLE
static struct gflux_mpk_base_map *gflux_mpk_base_maps;
static unsigned int gflux_mpk_base_map_count;

static bool gflux_mpk_ranges_compact(struct gflux_mpk_base_map *maps,
				    unsigned int *nr)
{
	unsigned int i, out = 0;

	for (i = 0; i < *nr; i++) {
		if (maps[i].start >= maps[i].end)
			return false;
		if (i && maps[i - 1].start > maps[i].start)
			return false;

		if (out && maps[out - 1].end >= maps[i].start) {
			if (maps[i].end > maps[out - 1].end)
				maps[out - 1].end = maps[i].end;
			continue;
		}
		if (out != i)
			maps[out] = maps[i];
		out++;
	}
	*nr = out;
	return true;
}
#endif

#ifdef CONFIG_GFLUX_MPK
int gflux_mpk_uaccess_init(void)
{
#ifdef CONFIG_GFLUX_EXECUTABLE
	/* Boot admission already validated R0's immutable reserved-range table. */
	return 0;
#else
	struct gflux_mpk_base_map *maps;
	unsigned int nr = 0, fetched = 0;
	int ret;

	ret = gflux_host_dev_get_base_maps(NULL, 0, &nr);
	if (ret != -ENOSPC || !nr) {
		if (!ret)
			ret = -ENOENT;
		return ret;
	}

	maps = kcalloc(nr, sizeof(*maps), GFP_KERNEL);
	if (!maps)
		return -ENOMEM;

	ret = gflux_host_dev_get_base_maps(maps, nr, &fetched);
	if (ret || fetched != nr) {
		kfree(maps);
		if (!ret)
			ret = -EAGAIN;
		return ret;
	}
	if (!gflux_mpk_ranges_compact(maps, &fetched)) {
		kfree(maps);
		return -EINVAL;
	}

	WRITE_ONCE(gflux_mpk_base_maps, maps);
	smp_store_release(&gflux_mpk_base_map_count, fetched);
	pr_info("protecting %u pre-application host VMA ranges (%u raw)\n",
		fetched, nr);
	return 0;
#endif
}

void gflux_mpk_uaccess_enter(void)
{
	current->thread.mpk_uaccess_depth++;
}

void gflux_mpk_uaccess_exit(void)
{
	current->thread.mpk_uaccess_depth--;
}

unsigned int gflux_mpk_uaccess_suspend(void)
{
	unsigned int depth = current->thread.mpk_uaccess_depth;

	current->thread.mpk_uaccess_depth = 0;
	return depth;
}

void gflux_mpk_uaccess_resume(unsigned int depth)
{
	current->thread.mpk_uaccess_depth = depth;
}

void gflux_mpk_uaccess_reset(void)
{
	current->thread.mpk_uaccess_depth = 0;
}
#endif

bool gflux_mpk_uaccess_range_ok(const void __user *addr, unsigned long len)
{
#ifdef CONFIG_GFLUX_EXECUTABLE
	unsigned long start = (unsigned long)addr;

	return gflux_guest_data_range_valid(start, len) &&
		(!len || !current->mm || !gflux_rewrite_range_busy(current->mm, start, start + len));
#else
	const struct gflux_mpk_base_map *maps;
	unsigned long start = (unsigned long)addr;
	unsigned long end;
	unsigned int lo, hi, nr;

	if (!len)
		return true;
	if (start >= TASK_SIZE || len > TASK_SIZE - start ||
	    check_add_overflow(start, len, &end))
		return false;

	nr = smp_load_acquire(&gflux_mpk_base_map_count);
	maps = READ_ONCE(gflux_mpk_base_maps);

	lo = 0;
	hi = nr;
	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (maps[mid].end <= start)
			lo = mid + 1;
		else
			hi = mid;
	}

	return lo == nr || maps[lo].start >= end;
#endif
}

bool gflux_mpk_uaccess_ok(const void __user *addr, unsigned long len)
{
#ifndef CONFIG_GFLUX_EXECUTABLE
	if (!current->thread.mpk_uaccess_depth)
		return true;
#endif
	return gflux_mpk_uaccess_range_ok(addr, len);
}
EXPORT_SYMBOL(gflux_mpk_uaccess_ok);
