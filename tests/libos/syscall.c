// SPDX-License-Identifier: GPL-2.0
/* Full R3->R0 syscall gate with no operation-specific work. */
#include <linux/init.h>
#include <linux/bug.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/preempt.h>
#include <linux/sort.h>
#include <asm/r0_call.h>
#include <uapi/gflux/abi.h>

#define R0_SYSCALL_SAMPLES 512
#define R0_SYSCALL_WARMUP 32

static u64 empty_ticks[R0_SYSCALL_SAMPLES];
static u64 baseline_ticks[R0_SYSCALL_SAMPLES];

static __always_inline u64 syscall_ticks(void)
{
	u32 lo, hi;

	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return (u64)hi << 32 | lo;
}

static int compare_ticks(const void *left, const void *right)
{
	u64 a = *(const u64 *)left, b = *(const u64 *)right;

	return (a > b) - (a < b);
}

static int __init gflux_empty_syscall_bench(void)
{
	u64 start;
	unsigned long flags;
	unsigned int i;
	long result = 0;

	/* Operation 0 is unassigned. It exercises entry, domain/owner checks,
	 * dispatch and return, but no MM/IPI/device operation body.
	 */
	migrate_disable();
	local_irq_save(flags);
	for (i = 0; i < R0_SYSCALL_WARMUP; i++)
		result = gflux_abi_syscall1(0, 0);
	for (i = 0; i < R0_SYSCALL_SAMPLES; i++) {
		start = syscall_ticks();
		barrier();
		baseline_ticks[i] = syscall_ticks() - start;
		start = syscall_ticks();
		result = gflux_abi_syscall1(0, 0);
		empty_ticks[i] = syscall_ticks() - start;
	}
	local_irq_restore(flags);
	migrate_enable();
	BUG_ON(result != GFLUX_GATE_INVALID_ARGUMENT);
	sort(baseline_ticks, R0_SYSCALL_SAMPLES, sizeof(baseline_ticks[0]),
	     compare_ticks, NULL);
	sort(empty_ticks, R0_SYSCALL_SAMPLES, sizeof(empty_ticks[0]),
	     compare_ticks, NULL);
	pr_info("gflux empty R0 syscall: samples=%u op=0 result=%ld baseline_min=%llu baseline_median=%llu gate_min=%llu gate_median=%llu gate_p95=%llu gate_max=%llu\n",
		R0_SYSCALL_SAMPLES, result, baseline_ticks[0],
		baseline_ticks[R0_SYSCALL_SAMPLES / 2], empty_ticks[0],
		empty_ticks[R0_SYSCALL_SAMPLES / 2],
		empty_ticks[(R0_SYSCALL_SAMPLES - 1) * 95 / 100],
		empty_ticks[R0_SYSCALL_SAMPLES - 1]);
	return 0;
}
late_initcall(gflux_empty_syscall_bench);
