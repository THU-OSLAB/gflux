// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) "flux_host_compat_check: " fmt

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/user_namespace.h>

#include "compat/mm.h"

static unsigned int checks;
module_param(checks, uint, 0444);

static void toggle_flag(struct mm_struct *mm, unsigned int bit)
{
#ifdef MMF_INIT_LEGACY_MASK
	if (mm_flags_test(bit, mm))
		mm_flags_clear(bit, mm);
	else
		mm_flags_set(bit, mm);
#else
	mm->flags ^= BIT(bit);
#endif
}

#define EXPECT(condition) do { \
	if (!(condition)) { \
		pr_err("failed: %s\n", #condition); \
		ret = -EINVAL; \
		goto out; \
	} \
	checks++; \
} while (0)

static int __init compat_check_init(void)
{
	struct mm_struct *a, *b;
	unsigned long mask;
	unsigned int bit;
	int ret = 0;

	/* Only the flags/namespace fields are used; these are not live MMs. */
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!a || !b) {
		ret = -ENOMEM;
		goto out;
	}
#ifdef MMF_INIT_LEGACY_MASK
	mask = MMF_INIT_LEGACY_MASK;
#else
	mask = MMF_INIT_MASK;
#endif
	EXPECT(flux_compat_mm_inherited_equal(a, b));
	for_each_set_bit(bit, &mask, BITS_PER_LONG) {
		toggle_flag(b, bit);
		EXPECT(!flux_compat_mm_inherited_equal(a, b));
		toggle_flag(a, bit);
		EXPECT(flux_compat_mm_inherited_equal(a, b));
		toggle_flag(a, bit);
		toggle_flag(b, bit);
	}
	/* Incidental MM history must not become an inherited ABI constraint. */
	toggle_flag(b, MMF_HAS_PINNED);
	EXPECT(flux_compat_mm_inherited_equal(a, b));
	toggle_flag(b, MMF_HAS_PINNED);
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 2, 0)
	b->user_ns = &init_user_ns;
	EXPECT(!flux_compat_mm_inherited_equal(a, b));
	a->user_ns = b->user_ns;
	EXPECT(flux_compat_mm_inherited_equal(a, b));
#endif
	pr_info("PASS checks=%u\n", checks);
out:
	kfree(b);
	kfree(a);
	return ret;
}

static void __exit compat_check_exit(void)
{
}

module_init(compat_check_init);
module_exit(compat_check_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Flux inherited MM compatibility regression");
