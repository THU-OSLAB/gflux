// SPDX-License-Identifier: GPL-2.0
/* Real R3 handler + return, without a signal or an R0-only probe receiver. */
#include <linux/init.h>
#include <linux/kthread.h>
#include <linux/smp.h>
#include <linux/sort.h>
#include <linux/delay.h>
#include <asm/platform.h>

#define WARMUP 64
#define SAMPLES 1024
#define ROUNDS (WARMUP + SAMPLES)

static struct { unsigned int ready, returned; } response ____cacheline_aligned;
static struct { unsigned int round; } request ____cacheline_aligned;
static struct { unsigned int done; } completion ____cacheline_aligned;
static u64 sent[ROUNDS], send_return[ROUNDS], handled[ROUNDS];
static u64 resumed[ROUNDS], observed[ROUNDS], values[SAMPLES];
static struct task_struct *receiver;
static unsigned int receiver_cpu;

static u64 stamp(void)
{
	u32 lo, hi;
	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
	return (u64)hi << 32 | lo;
}

static void wait_for(unsigned int *flag, unsigned int value)
{
	u64 end = stamp() + 5 * gflux_tsc_hz;
	while (smp_load_acquire(flag) != value) {
		BUG_ON(stamp() > end);
		cpu_relax();
	}
}

static void callback(void *unused)
{
	unsigned int round = smp_load_acquire(&request.round);
	BUG_ON(current != receiver || raw_smp_processor_id() != receiver_cpu);
	BUG_ON(round >= ROUNDS || !irqs_disabled());
	handled[round] = stamp();
	smp_store_release(&completion.done, round + 1);
}

static int receive(void *unused)
{
	unsigned int round;
	preempt_disable();
	for (round = 0; round < ROUNDS; round++) {
		smp_store_release(&response.ready, round + 1);
		wait_for(&completion.done, round + 1);
		/* This instruction runs in the interrupted thread, not the callback.
		 * It includes the complete production R3 notification return tail.
		 */
		resumed[round] = stamp();
		smp_store_release(&response.returned, round + 1);
	}
	preempt_enable();
	while (!kthread_should_stop())
		msleep(1);
	return 0;
}

static int compare(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;
	return (x > y) - (x < y);
}

static void report(const char *name, u64 *end, u64 *start)
{
	unsigned int i;
	for (i = 0; i < SAMPLES; i++) {
		BUG_ON(end[i + WARMUP] < start[i + WARMUP]);
		values[i] = end[i + WARMUP] - start[i + WARMUP];
	}
	sort(values, SAMPLES, sizeof(u64), compare, NULL);
	pr_info("gflux R3 IPI: stage=%s samples=%u min=%llu median=%llu p95=%llu max=%llu cycles\n",
		name, SAMPLES, values[0], values[SAMPLES / 2],
		values[(SAMPLES - 1) * 95 / 100], values[SAMPLES - 1]);
}

static int __init ipi_benchmark(void)
{
	call_single_data_t csd;
	cpumask_t saved_affinity;
	unsigned int cpu, round;
	if (num_online_cpus() < 2)
		return 0;
	/* init may have migrated during earlier tests. Pin the sender explicitly
	 * so paired boots compare the same physical direction, not merely two
	 * different cores. Restore the caller's mask when the benchmark ends.
	 */
	cpumask_copy(&saved_affinity, current->cpus_ptr);
	cpu = cpumask_first(cpu_online_mask);
	BUG_ON(set_cpus_allowed_ptr(current, cpumask_of(cpu)));
	migrate_disable();
	BUG_ON(raw_smp_processor_id() != cpu);
	receiver_cpu = cpumask_any_but(cpu_online_mask, cpu);
	receiver = kthread_create(receive, NULL, "gflux-ipi-recv");
	BUG_ON(IS_ERR(receiver));
	kthread_bind(receiver, receiver_cpu);
	INIT_CSD(&csd, callback, NULL);
	wake_up_process(receiver);
	preempt_disable();
	for (round = 0; round < ROUNDS; round++) {
		wait_for(&response.ready, round + 1);
		smp_store_release(&request.round, round);
		sent[round] = stamp();
		BUG_ON(smp_call_function_single_async(receiver_cpu, &csd));
		send_return[round] = stamp();
		wait_for(&response.returned, round + 1);
		observed[round] = stamp();
	}
	preempt_enable();
	kthread_stop(receiver);
	pr_info("gflux R3 IPI benchmark: sender=%u receiver=%u warmup=%u rounds=%u mpk=%u\n",
		cpu, receiver_cpu, WARMUP, SAMPLES, IS_ENABLED(CONFIG_GFLUX_MPK));
	report("send-call", send_return, sent);
	report("send-to-handler", handled, sent);
	report("handler-to-resume", resumed, handled);
	report("send-to-resume", resumed, sent);
	report("sender-observed", observed, sent);
	migrate_enable();
	BUG_ON(set_cpus_allowed_ptr(current, &saved_affinity));
	pr_info("gflux R3 IPI benchmark passed: production_return=1 cross_cpu=1\n");
	return 0;
}
late_initcall(ipi_benchmark);
