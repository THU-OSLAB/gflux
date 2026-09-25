/* SPDX-License-Identifier: GPL-2.0 */
/* Freestanding CPL3-to-CPL3 gFlux IPI benchmark, without Linux signals. */
#include <asm/notify.h>

#define DIRECT_VECTOR 6U
#define WARMUP 64U
#define SAMPLES 1024U
#define ROUNDS (WARMUP + SAMPLES)

struct send_probe {
	__u64 logical_id;
	__u64 target;
	__u64 arm;
	__u64 result;
};

#define SHARED(name) \
	__attribute__((section(".user_bss"), aligned(64))) volatile __u64 name

SHARED(gflux_ipi_bench_arm);
SHARED(gflux_ipi_bench_sender_logical);
SHARED(gflux_ipi_bench_receiver_logical);
SHARED(gflux_ipi_bench_receiver_cpu);
SHARED(gflux_ipi_bench_index);
SHARED(gflux_ipi_bench_ready);
SHARED(gflux_ipi_bench_entered);
SHARED(gflux_ipi_bench_returned);
SHARED(gflux_ipi_bench_ack);
SHARED(gflux_ipi_bench_done);
SHARED(gflux_ipi_bench_receiver_done);
SHARED(gflux_ipi_bench_error);
SHARED(gflux_ipi_bench_t0[ROUNDS]);
SHARED(gflux_ipi_bench_t1[ROUNDS]);
SHARED(gflux_ipi_bench_r0[ROUNDS]);
SHARED(gflux_ipi_bench_r0_exit[ROUNDS]);
SHARED(gflux_ipi_bench_t2[ROUNDS]);
SHARED(gflux_ipi_bench_t3[ROUNDS]);
SHARED(gflux_ipi_bench_t4[ROUNDS]);
SHARED(gflux_ipi_bench_empty[SAMPLES]);

static __attribute__((always_inline)) inline __u64 ticks(void)
{
	unsigned int lo, hi;
	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return ((__u64)hi << 32) | lo;
}

static __attribute__((always_inline)) inline void wait_for(volatile __u64 *value, __u64 expected)
{
	while (__atomic_load_n(value, __ATOMIC_ACQUIRE) < expected)
		asm volatile("pause" : : : "memory");
}

__attribute__((section(".user_text")))
void gflux_ipi_bench_probe(struct send_probe *probe)
{
	__u64 arm;
	unsigned int i;
	long result;

	do {
		arm = __atomic_load_n(&gflux_ipi_bench_arm, __ATOMIC_ACQUIRE);
		if (!arm)
			asm volatile("pause" : : : "memory");
	} while (!arm);
	if (arm != 1)
		return;
	if (probe->logical_id == gflux_ipi_bench_receiver_logical) {
		for (i = 0; i < ROUNDS; i++) {
			__atomic_store_n(&gflux_ipi_bench_ready, i + 1, __ATOMIC_RELEASE);
			wait_for(&gflux_ipi_bench_entered, i + 1);
			gflux_ipi_bench_t3[i] = ticks();
			__atomic_store_n(&gflux_ipi_bench_returned, i + 1, __ATOMIC_RELEASE);
			wait_for(&gflux_ipi_bench_ack, i + 1);
		}
		__atomic_store_n(&gflux_ipi_bench_receiver_done, 1, __ATOMIC_RELEASE);
		return;
	}
	if (probe->logical_id != gflux_ipi_bench_sender_logical)
		return;
	for (i = 0; i < ROUNDS; i++) {
		wait_for(&gflux_ipi_bench_ready, i + 1);
		__atomic_store_n(&gflux_ipi_bench_index, i, __ATOMIC_RELEASE);
		gflux_ipi_bench_t0[i] = ticks();
		result = gflux_notify_send(probe->target, DIRECT_VECTOR);
		gflux_ipi_bench_t1[i] = ticks();
		if (result != GFLUX_GATE_SUCCESS) {
			__atomic_store_n(&gflux_ipi_bench_error, 1, __ATOMIC_RELEASE);
			break;
		}
		wait_for(&gflux_ipi_bench_returned, i + 1);
		gflux_ipi_bench_t4[i] = ticks();
		__atomic_store_n(&gflux_ipi_bench_ack, i + 1, __ATOMIC_RELEASE);
	}
	if (i == ROUNDS) {
		for (i = 0; i < SAMPLES; i++) {
			__u64 start = ticks();
			result = gflux_notify_send(~0UL, DIRECT_VECTOR);
			gflux_ipi_bench_empty[i] = ticks() - start;
			if (result != GFLUX_GATE_INVALID_ARGUMENT) {
				__atomic_store_n(&gflux_ipi_bench_error, 2, __ATOMIC_RELEASE);
				break;
			}
		}
	}
	__atomic_store_n(&gflux_ipi_bench_done, 1, __ATOMIC_RELEASE);
}

__attribute__((section(".user_text")))
void gflux_ipi_bench_entry(void)
{
	__u64 index = __atomic_load_n(&gflux_ipi_bench_index, __ATOMIC_ACQUIRE);
	if (index >= ROUNDS)
		return;
	gflux_ipi_bench_t2[index] = ticks();
	__atomic_store_n(&gflux_ipi_bench_entered, index + 1, __ATOMIC_RELEASE);
}
