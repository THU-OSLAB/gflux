/* SPDX-License-Identifier: GPL-2.0 */
/* Cross-core signal time line; no syscall or counter read in the timed wait. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define WARMUP 32U
#define SAMPLES 1024U
#define ROUNDS (WARMUP + SAMPLES)

static atomic_uint ready, seen, returned, acknowledged, armed;
static uint64_t start_tsc[ROUNDS], send_return_tsc[ROUNDS];
static uint64_t handler_entry_tsc[ROUNDS], handler_return_tsc[ROUNDS], observed_tsc[ROUNDS];
static unsigned int cpus[2];
static pthread_t receiver;

static void fail(const char *what)
{
	fprintf(stderr, "[native-ipi-breakdown] FAILED: %s errno=%d\n", what, errno);
	exit(2);
}
#define CHECK(condition, message) do { if (!(condition)) fail(message); } while (0)

static uint64_t ticks(void)
{
	unsigned int low, high;
	__asm__ volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
	return (uint64_t)high << 32 | low;
}

static void pin(unsigned int cpu)
{
	cpu_set_t mask;
	CPU_ZERO(&mask); CPU_SET(cpu, &mask);
	CHECK(!sched_setaffinity(0, sizeof(mask), &mask), "pin CPU");
}

static void wait_for(atomic_uint *flag, unsigned int value)
{
	while (atomic_load_explicit(flag, memory_order_acquire) < value)
		__asm__ volatile("pause" : : : "memory");
}

static void on_signal(int signum)
{
	unsigned int index = atomic_load_explicit(&armed, memory_order_relaxed);
	if (signum != SIGUSR1 || index >= ROUNDS) return;
	handler_entry_tsc[index] = ticks();
	atomic_store_explicit(&seen, index + 1, memory_order_release);
}

static void *receive(void *unused)
{
	unsigned int i;
	(void)unused;
	pin(cpus[1]);
	for (i = 0; i < ROUNDS; i++) {
		atomic_store_explicit(&ready, i + 1, memory_order_release);
		wait_for(&seen, i + 1);
		handler_return_tsc[i] = ticks();
		atomic_store_explicit(&returned, i + 1, memory_order_release);
		wait_for(&acknowledged, i + 1);
	}
	return NULL;
}

static int compare(const void *left, const void *right)
{
	uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
	return (a > b) - (a < b);
}

static int compare_signed(const void *left, const void *right)
{
	int64_t a = *(const int64_t *)left, b = *(const int64_t *)right;
	return (a > b) - (a < b);
}

static void report(const char *label, const char *stage, uint64_t *values)
{
	qsort(values, SAMPLES, sizeof(values[0]), compare);
	printf("IPIBENCH label=%s stage=%s samples=%u sender_cpu=%u receiver_cpu=%u"
	       " min=%" PRIu64 " median=%" PRIu64 " p95=%" PRIu64 " max=%" PRIu64 "\n",
	       label, stage, SAMPLES, cpus[0], cpus[1], values[0], values[SAMPLES / 2],
	       values[(SAMPLES - 1) * 95 / 100], values[SAMPLES - 1]);
}

static void report_signed(const char *label, const char *stage, int64_t *values)
{
	qsort(values, SAMPLES, sizeof(values[0]), compare_signed);
	printf("IPIBENCH label=%s stage=%s samples=%u sender_cpu=%u receiver_cpu=%u"
	       " min=%" PRIi64 " median=%" PRIi64 " p95=%" PRIi64 " max=%" PRIi64 "\n",
	       label, stage, SAMPLES, cpus[0], cpus[1], values[0], values[SAMPLES / 2],
	       values[(SAMPLES - 1) * 95 / 100], values[SAMPLES - 1]);
}

int main(int argc, char **argv)
{
	static uint64_t send_cost[SAMPLES], delivery[SAMPLES], handler_tail[SAMPLES];
	static uint64_t observe_tail[SAMPLES], roundtrip[SAMPLES];
	static int64_t handoff[SAMPLES];
	struct sigaction action = {.sa_handler = on_signal};
	cpu_set_t allowed;
	unsigned int i, cpu, found = 0;
	const char *label = argc > 1 ? argv[1] : "native";

	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed), "affinity query");
	for (cpu = 0; cpu < CPU_SETSIZE && found < 2; cpu++)
		if (CPU_ISSET(cpu, &allowed)) cpus[found++] = cpu;
	CHECK(found == 2, "two allowed CPUs");
	CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGUSR1, &action, NULL), "signal action");
	CHECK(!pthread_create(&receiver, NULL, receive, NULL), "receiver thread");
	pin(cpus[0]);
	for (i = 0; i < ROUNDS; i++) {
		wait_for(&ready, i + 1);
		atomic_store_explicit(&armed, i, memory_order_relaxed);
		start_tsc[i] = ticks();
		CHECK(!pthread_kill(receiver, SIGUSR1), "send signal");
		send_return_tsc[i] = ticks();
		wait_for(&returned, i + 1);
		observed_tsc[i] = ticks();
		atomic_store_explicit(&acknowledged, i + 1, memory_order_release);
	}
	CHECK(!pthread_join(receiver, NULL), "join receiver");
	for (i = WARMUP; i < ROUNDS; i++) {
		unsigned int sample = i - WARMUP;
		CHECK(start_tsc[i] <= send_return_tsc[i] &&
		      start_tsc[i] <= handler_entry_tsc[i] &&
		      handler_entry_tsc[i] <= handler_return_tsc[i] &&
		      handler_return_tsc[i] <= observed_tsc[i], "TSC order");
		send_cost[sample] = send_return_tsc[i] - start_tsc[i];
		handoff[sample] = (int64_t)handler_entry_tsc[i] - (int64_t)send_return_tsc[i];
		delivery[sample] = handler_entry_tsc[i] - start_tsc[i];
		handler_tail[sample] = handler_return_tsc[i] - handler_entry_tsc[i];
		observe_tail[sample] = observed_tsc[i] - handler_return_tsc[i];
		roundtrip[sample] = observed_tsc[i] - start_tsc[i];
	}
	report(label, "sender-pthread-kill-return", send_cost);
	report_signed(label, "sender-return-to-handler-entry", handoff);
	report(label, "send-to-handler-entry", delivery);
	report(label, "handler-entry-to-return", handler_tail);
	report(label, "handler-return-to-observed", observe_tail);
	report(label, "send-to-observed", roundtrip);
	puts("[native-ipi-breakdown] passed: signal_samples=1024");
	return 0;
}
