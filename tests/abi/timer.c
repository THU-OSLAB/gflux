// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdio.h>
#include <uapi/gflux/timer.h>

/* The sidecar's exact load/CAS protocol, including failed stale snapshots. */
static int expire(struct gflux_timer_state *timer, __u64 now)
{
	__u64 old = __atomic_load_n(&timer->deadline, __ATOMIC_ACQUIRE);

	return old && !(old & GFLUX_TIMER_PENDING) && old <= now &&
		__atomic_compare_exchange_n(&timer->deadline, &old,
			old | GFLUX_TIMER_PENDING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

int main(void)
{
	struct gflux_timer_state timer = {0};
	__u64 stale;

	assert(gflux_timer_arm(&timer, 10, 10));
	assert(!expire(&timer, 19));
	assert(expire(&timer, 20));
	assert(!expire(&timer, 1000000)); /* Never resend. */
	assert(gflux_timer_claim(&timer));
	assert(!gflux_timer_claim(&timer));

	/* Cancel and rearm between expiry and receipt of its hardware IPI. */
	assert(gflux_timer_arm(&timer, 10, 10));
	assert(expire(&timer, 20));
	assert(gflux_timer_arm(&timer, 21, 50));
	assert(!gflux_timer_claim(&timer));
	assert(!expire(&timer, 70));
	assert(expire(&timer, 71));
	assert(gflux_timer_claim(&timer));

	/* Rearm wins over the sidecar's earlier load. */
	assert(gflux_timer_arm(&timer, 10, 10));
	stale = timer.deadline;
	assert(gflux_timer_arm(&timer, 21, 50));
	assert(!__atomic_compare_exchange_n(&timer.deadline, &stale,
		20 | GFLUX_TIMER_PENDING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
	assert(timer.deadline == 71);
	assert(!gflux_timer_arm(&timer, GFLUX_TIMER_PENDING - 1, 2));
	assert(timer.deadline == 71);
	assert(gflux_timer_arm(&timer, 0, 0));
	assert(!expire(&timer, 100));
	assert(!gflux_timer_claim(&timer));
	puts("gflux shared timer ABI passed: rearm=1 cancel=1 stale_cas=1 no_resend=1");
	return 0;
}
