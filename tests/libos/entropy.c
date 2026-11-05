// SPDX-License-Identifier: GPL-2.0
/* Exercise the real provider after registration, including first allocation. */
#include <crypto/rng.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/ktime.h>

static int __init gflux_entropy_test(void)
{
	struct crypto_rng *first, *second;
	u8 a[32], b[32];
	int ret;
	u64 start, first_ns, second_ns;

	start = ktime_get_ns();
	first = crypto_alloc_rng("jitterentropy_rng", 0, 0);
	if (IS_ERR(first))
		panic("gflux Jitter RNG allocation failed: %ld", PTR_ERR(first));
	first_ns = ktime_get_ns() - start;
	start = ktime_get_ns();
	second = crypto_alloc_rng("jitterentropy_rng", 0, 0);
	if (IS_ERR(second))
		panic("gflux second Jitter RNG allocation failed: %ld", PTR_ERR(second));
	second_ns = ktime_get_ns() - start;
	ret = crypto_rng_get_bytes(first, a, sizeof(a));
	if (!ret)
		ret = crypto_rng_get_bytes(second, b, sizeof(b));
	if (ret || !memcmp(a, b, sizeof(a)))
		panic("gflux Jitter RNG collection failed: %d", ret);
	memzero_explicit(a, sizeof(a));
	memzero_explicit(b, sizeof(b));
	crypto_free_rng(first);
	crypto_free_rng(second);
	pr_info("gflux Jitter RNG test passed: first_use=1 independent_collectors=2 first_alloc_us=%llu second_alloc_us=%llu\n",
		first_ns / 1000, second_ns / 1000);
	return 0;
}
late_initcall(gflux_entropy_test);
