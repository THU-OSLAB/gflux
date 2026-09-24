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

#ifdef GFLUX_DIRECT_IPI_BENCH
#define SHARED(name) \
	__attribute__((section(".user_bss"), aligned(64))) volatile __u64 name

SHARED(gflux_direct_arm);
SHARED(gflux_direct_sender_logical);
SHARED(gflux_direct_receiver_logical);
SHARED(gflux_direct_receiver_cpu);
SHARED(gflux_direct_index);
SHARED(gflux_direct_ready);
SHARED(gflux_direct_entered);
SHARED(gflux_direct_returned);
SHARED(gflux_direct_ack);
SHARED(gflux_direct_done);
SHARED(gflux_direct_receiver_done);
SHARED(gflux_direct_error);
SHARED(gflux_direct_t0[ROUNDS]);
SHARED(gflux_direct_t1[ROUNDS]);
SHARED(gflux_direct_r0[ROUNDS]);
SHARED(gflux_direct_r0_exit[ROUNDS]);
SHARED(gflux_direct_t2[ROUNDS]);
SHARED(gflux_direct_t3[ROUNDS]);
SHARED(gflux_direct_t4[ROUNDS]);
SHARED(gflux_direct_empty[SAMPLES]);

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
#endif

__attribute__((section(".user_text")))
void gflux_direct_ipi_probe(struct send_probe *probe)
{
#ifdef GFLUX_DIRECT_IPI_BENCH
	__u64 arm;
	unsigned int i;
	long result;

	do {
		arm = __atomic_load_n(&gflux_direct_arm, __ATOMIC_ACQUIRE);
		if (!arm)
			asm volatile("pause" : : : "memory");
	} while (!arm);
	if (arm != 1)
		return;
	if (probe->logical_id == gflux_direct_receiver_logical) {
		for (i = 0; i < ROUNDS; i++) {
			__atomic_store_n(&gflux_direct_ready, i + 1, __ATOMIC_RELEASE);
			wait_for(&gflux_direct_entered, i + 1);
			gflux_direct_t3[i] = ticks();
			__atomic_store_n(&gflux_direct_returned, i + 1, __ATOMIC_RELEASE);
			wait_for(&gflux_direct_ack, i + 1);
		}
		__atomic_store_n(&gflux_direct_receiver_done, 1, __ATOMIC_RELEASE);
		return;
	}
	if (probe->logical_id != gflux_direct_sender_logical)
		return;
	for (i = 0; i < ROUNDS; i++) {
		wait_for(&gflux_direct_ready, i + 1);
		__atomic_store_n(&gflux_direct_index, i, __ATOMIC_RELEASE);
		gflux_direct_t0[i] = ticks();
		result = gflux_notify_send(probe->target, DIRECT_VECTOR);
		gflux_direct_t1[i] = ticks();
		if (result != GFLUX_GATE_SUCCESS) {
			__atomic_store_n(&gflux_direct_error, 1, __ATOMIC_RELEASE);
			break;
		}
		wait_for(&gflux_direct_returned, i + 1);
		gflux_direct_t4[i] = ticks();
		__atomic_store_n(&gflux_direct_ack, i + 1, __ATOMIC_RELEASE);
	}
	if (i == ROUNDS) {
		for (i = 0; i < SAMPLES; i++) {
			__u64 start = ticks();
			result = gflux_notify_send(~0UL, DIRECT_VECTOR);
			gflux_direct_empty[i] = ticks() - start;
			if (result != GFLUX_GATE_INVALID_ARGUMENT) {
				__atomic_store_n(&gflux_direct_error, 2, __ATOMIC_RELEASE);
				break;
			}
		}
	}
	__atomic_store_n(&gflux_direct_done, 1, __ATOMIC_RELEASE);
#else
	(void)probe;
#endif
}

__attribute__((section(".user_text")))
void gflux_direct_ipi_entry(void)
{
#ifdef GFLUX_DIRECT_IPI_BENCH
	__u64 index = __atomic_load_n(&gflux_direct_index, __ATOMIC_ACQUIRE);
	if (index >= ROUNDS)
		return;
	gflux_direct_t2[index] = ticks();
	__atomic_store_n(&gflux_direct_entered, index + 1, __ATOMIC_RELEASE);
#endif
}
