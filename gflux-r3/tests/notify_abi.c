// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <asm/notify.h>
#include <asm/gflux_entry.h>
#include <uapi/asm/gflux_boot.h>
#include <uapi/asm/gflux_context.h>

#define STRESS_ITERATIONS 100000U
#define TEST_VECTOR_MASK (1ULL << 7)
#define PARTICIPANTS 3U

struct stress_context {
	struct gflux_notify_state notify;
	pthread_barrier_t begin;
	pthread_barrier_t end;
	_Bool producer_requests_entry;
	_Bool consumer_requests_entry;
};

static _Bool
post_notification(struct gflux_notify_state *notify, __u64 mask)
{
	__u64 old;

	__atomic_fetch_or(&notify->pending, mask, __ATOMIC_RELEASE);
	old = __atomic_fetch_or(&notify->state, GFLUX_NOTIFY_KICK,
				__ATOMIC_SEQ_CST);
	return (old & GFLUX_NOTIFY_ENABLED) != 0 &&
	       (old & GFLUX_NOTIFY_IN_HANDLER) == 0;
}

static void *
producer_thread(void *argument)
{
	struct stress_context *context = argument;
	unsigned int iteration;

	for (iteration = 0; iteration < STRESS_ITERATIONS; iteration++) {
		pthread_barrier_wait(&context->begin);
		context->producer_requests_entry =
			post_notification(&context->notify, TEST_VECTOR_MASK);
		pthread_barrier_wait(&context->end);
	}
	return NULL;
}

static void *
consumer_thread(void *argument)
{
	struct stress_context *context = argument;
	unsigned int iteration;

	for (iteration = 0; iteration < STRESS_ITERATIONS; iteration++) {
		pthread_barrier_wait(&context->begin);
		context->consumer_requests_entry =
			gflux_notify_enable(&context->notify);
		pthread_barrier_wait(&context->end);
	}
	return NULL;
}

static void
reset_iteration(struct stress_context *context)
{
	__atomic_store_n(&context->notify.state, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&context->notify.pending, 0, __ATOMIC_RELAXED);
	context->producer_requests_entry = 0;
	context->consumer_requests_entry = 0;
}

int
main(void)
{
	struct stress_context context = { 0 };
	pthread_t producer;
	pthread_t consumer;
	unsigned int iteration;
	unsigned long outer, inner;

	/* Linux flags preserve the previous enable state across nested saves.
	 * No pending work here, so enabling must not invoke the privileged gate.
	 */
	gflux_irq_enable(&context.notify);
	outer = gflux_irq_save(&context.notify);
	inner = gflux_irq_save(&context.notify);
	assert(outer == GFLUX_NOTIFY_ENABLED && inner == 0);
	gflux_irq_restore(&context.notify, inner);
	assert(gflux_irq_flags(&context.notify) == 0);
	gflux_irq_restore(&context.notify, outer);
	assert(gflux_irq_flags(&context.notify) == GFLUX_NOTIFY_ENABLED);

	assert(pthread_barrier_init(&context.begin, NULL, PARTICIPANTS) == 0);
	assert(pthread_barrier_init(&context.end, NULL, PARTICIPANTS) == 0);
	assert(pthread_create(&producer, NULL, producer_thread, &context) == 0);
	assert(pthread_create(&consumer, NULL, consumer_thread, &context) == 0);

	for (iteration = 0; iteration < STRESS_ITERATIONS; iteration++) {
		reset_iteration(&context);
		pthread_barrier_wait(&context.begin);
		pthread_barrier_wait(&context.end);
		assert(gflux_notify_pending(&context.notify) == TEST_VECTOR_MASK);
		assert(context.producer_requests_entry ||
		       context.consumer_requests_entry);
		gflux_notify_disable(&context.notify);
	}

	assert(pthread_join(producer, NULL) == 0);
	assert(pthread_join(consumer, NULL) == 0);
	pthread_barrier_destroy(&context.begin);
	pthread_barrier_destroy(&context.end);
	puts("gflux-r3 notification ABI test passed");
	return 0;
}
