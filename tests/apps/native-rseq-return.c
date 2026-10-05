/* SPDX-License-Identifier: GPL-2.0 */
/* Verify mandatory rseq publication after a known CALL-ABI preemption. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

extern const ptrdiff_t __rseq_offset;
extern const unsigned int __rseq_size;
/* Shared with the guest-only ELF entry observer. */
unsigned int gflux_libc_entry_pkru;

struct rseq_area {
	uint32_t cpu_start, cpu;
	uint64_t cs;
	uint32_t flags, node, cid, reserved;
};
static atomic_uint request[2], acknowledged[2], finished[2];
#define ROUNDS 10000U
#define POISON UINT32_MAX

static void check(int ok, const char *message)
{
	if (!ok) {
		fprintf(stderr, "[native-rseq-return] FAILED: %s\n", message);
		exit(2);
	}
}

static void acknowledge(unsigned int peer)
{
	unsigned int value = atomic_load_explicit(&request[peer], memory_order_acquire);
	atomic_store_explicit(&acknowledged[peer], value, memory_order_release);
}

static void *worker(void *argument)
{
	unsigned int role = (uintptr_t)argument, peer = role ^ 1, round;
	volatile struct rseq_area *area =
		(void *)((char *)__builtin_thread_pointer() + __rseq_offset);
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(0, &mask);
	check(!sched_setaffinity(0, sizeof(mask), &mask), "pin CPU0");
	check(__rseq_size >= 28 && !area->cs, "automatic extended rseq registration");
	for (round = 1; round <= ROUNDS; round++) {
		/* Diagnostic canaries, not application use of the read-only ABI
		 * fields. CONFIG_DEBUG_RSEQ must be off for this probe. The kernel
		 * must republish these after preemption even on the same CPU.
		 */
		area->cpu_start = area->cpu = area->node = area->cid = POISON;
		atomic_store_explicit(&request[role], round, memory_order_release);
		while (atomic_load_explicit(&acknowledged[role], memory_order_acquire) < round) {
			acknowledge(peer);
			check(!sched_yield(), "CALL yield");
		}
		/* Both actors are on CPU0: the peer could acknowledge only after
		 * this actor's canaries were stored and it was switched out.
		 */
		check(area->cpu_start == 0 && area->cpu == 0 && area->node == 0 &&
		      area->cid != POISON && !area->cs, "rseq publication before CALL return");
	}
	atomic_store_explicit(&finished[role], 1, memory_order_release);
	while (!atomic_load_explicit(&finished[peer], memory_order_acquire)) {
		acknowledge(peer);
		check(!sched_yield(), "peer completion");
	}
	return NULL;
}

int main(void)
{
	pthread_t threads[2];
	unsigned int role;

	for (role = 0; role < 2; role++)
		check(!pthread_create(&threads[role], NULL, worker, (void *)(uintptr_t)role),
		      "pthread_create");
	for (role = 0; role < 2; role++)
		check(!pthread_join(threads[role], NULL), "pthread_join");
	printf("[native-rseq-return] %u mandatory publications passed\n", 2 * ROUNDS);
	return 0;
}
