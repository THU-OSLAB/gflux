// SPDX-License-Identifier: GPL-2.0
/*
 * Host descriptor events on host/linux.
 *
 * A vector in the dynamic range is bound to one host descriptor. The host
 * module polls the descriptor and posts the vector to the CPU that bound it
 * when the requested events occur. The handler runs from
 * gflux_dispatch_vector() in guest interrupt context, so it must not sleep.
 *
 * Each CPU owns the slots of the vectors posted to it and publishes them with
 * RCU, so dispatching never takes a lock: it reads the slot under
 * rcu_read_lock() and calls the handler it finds. Binding and unbinding are
 * set-up operations; they take the owning CPU's lock for the slot bookkeeping
 * and unbind waits with synchronize_rcu() until no dispatch still holds the
 * slot it releases.
 */
#define pr_fmt(fmt) "host_event: " fmt

#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/percpu.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/poll.h>
#include <linux/xarray.h>

#include <asm/host_dev.h>
#include <asm/event.h>

#include <gflux/linux/guest_image.h>
#include <gflux/linux/switcher.h>

/* Immutable once published; dispatch reads it without a lock. */
struct gflux_host_event_slot {
	int fd;
	unsigned int events;
	void (*handler)(void *);
	void *data;
};

struct gflux_host_event_cpu {
	/* Writers only: allocation and publication of this CPU's slots. */
	spinlock_t lock;
	unsigned long used;
	struct gflux_host_event_slot __rcu
		*slots[GFLUX_HOST_EVENT_VECTOR_COUNT];
};

static DEFINE_PER_CPU(struct gflux_host_event_cpu, gflux_host_event_cpus);

/* The first dynamic vector on CPU 0 carries coalesced, fd-tagged events. */
static DEFINE_XARRAY_FLAGS(gflux_host_watches, XA_FLAGS_LOCK_IRQ);

static_assert(GFLUX_HOST_EVENT_VECTOR_COUNT <= BITS_PER_LONG,
	      "host event slots exceed one allocation word");
static_assert(GFLUX_HOST_EVENT_VECTOR_BASE >= GFLUX_IRQ_VECTOR_IPI + GFLUX_IPI_NR,
	      "host event vectors overlap the IPI vectors");
/* pending is a __u64 in struct gflux_thread_state. */
static_assert(GFLUX_HOST_EVENT_VECTOR_BASE + GFLUX_HOST_EVENT_VECTOR_COUNT <= 64,
	      "host event vectors exceed the pending word");

/* Per-CPU locks need their lockdep state initialised before first use. */
static int __init gflux_host_event_init(void)
{
	int cpu;

	for_each_possible_cpu(cpu)
		spin_lock_init(&per_cpu(gflux_host_event_cpus, cpu).lock);
	__set_bit(0, &per_cpu(gflux_host_event_cpus, 0).used);
	return 0;
}
arch_initcall(gflux_host_event_init);

/*
 * Publish a slot on the CPU that will receive the vector and ask the module
 * to poll @host_fd. The slot is visible before the module call, so a dispatch
 * that arrives as the ioctl returns already finds its handler.
 */
static int gflux_host_event_install(int host_fd, unsigned int events,
				    void (*handler)(void *), void *data)
{
	struct gflux_host_event_slot *slot;
	struct gflux_host_event_cpu *cpu_events;
	struct gflux_host_event request;
	unsigned long flags;
	int cpu, index, vector;
	long ret;

	if (host_fd < 0 || !events)
		return -EINVAL;

	slot = kzalloc(sizeof(*slot), GFP_KERNEL);
	if (!slot)
		return -ENOMEM;
	slot->fd = host_fd;
	slot->events = events;
	slot->handler = handler;
	slot->data = data;

	cpu = raw_smp_processor_id();
	cpu_events = per_cpu_ptr(&gflux_host_event_cpus, cpu);
	spin_lock_irqsave(&cpu_events->lock, flags);
	index = find_first_zero_bit(&cpu_events->used,
				    GFLUX_HOST_EVENT_VECTOR_COUNT);
	if (index == GFLUX_HOST_EVENT_VECTOR_COUNT) {
		spin_unlock_irqrestore(&cpu_events->lock, flags);
		kfree(slot);
		return -ENOSPC;
	}
	__set_bit(index, &cpu_events->used);
	rcu_assign_pointer(cpu_events->slots[index], slot);
	spin_unlock_irqrestore(&cpu_events->lock, flags);

	vector = GFLUX_HOST_EVENT_VECTOR_BASE + index;
	request.fd = host_fd;
	request.events = events;
	request.cpu = cpu;
	request.vector = vector;
	ret = gflux_host_dev_call_mm(GFLUX_DEV_IO_EVENT_BIND,
				     (unsigned long)&request);
	if (ret < 0) {
		RCU_INIT_POINTER(cpu_events->slots[index], NULL);
		synchronize_rcu();
		spin_lock_irqsave(&cpu_events->lock, flags);
		__clear_bit(index, &cpu_events->used);
		spin_unlock_irqrestore(&cpu_events->lock, flags);
		kfree(slot);
		return (int)ret;
	}

	return vector;
}

/**
 * gflux_host_event_bind - bind @host_fd readiness to a dynamic guest vector
 * @host_fd: host process descriptor, non-blocking
 * @events: poll events that post the vector
 *
 * Returns the allocated vector, or a negative errno.
 */
int gflux_host_event_bind(int host_fd, unsigned int events)
{
	return gflux_host_event_install(host_fd, events, NULL, NULL);
}

/**
 * gflux_host_event_register - bind @host_fd and dispatch @handler
 * @host_fd: host process descriptor, non-blocking
 * @events: poll events that post the vector
 * @handler: interrupt-context callback; must not sleep
 * @data: argument passed to @handler
 *
 * Returns the allocated vector, or a negative errno.
 */
int gflux_host_event_register(int host_fd, unsigned int events,
			      void (*handler)(void *), void *data)
{
	if (!handler)
		return -EINVAL;

	return gflux_host_event_install(host_fd, events, handler, data);
}

/**
 * gflux_host_event_unbind - stop events for @host_fd and free its vector
 * @host_fd: descriptor passed to gflux_host_event_bind()
 *
 * Runs in process context. Withdrawing the slot and waiting for
 * synchronize_rcu() guarantees that no handler still runs when the module
 * stops posting the vector, so the descriptor is safe to close afterwards.
 */
void gflux_host_event_unbind(int host_fd)
{
	struct gflux_host_event_slot *slot = NULL;
	struct gflux_host_event_cpu *cpu_events = NULL;
	struct gflux_host_event request = {};
	unsigned long flags;
	int cpu, index;

	if (host_fd < 0)
		return;

	for_each_possible_cpu(cpu) {
		cpu_events = per_cpu_ptr(&gflux_host_event_cpus, cpu);
		spin_lock_irqsave(&cpu_events->lock, flags);
		for (index = 0; index < GFLUX_HOST_EVENT_VECTOR_COUNT; index++) {
			slot = rcu_dereference_protected(cpu_events->slots[index],
							 lockdep_is_held(&cpu_events->lock));
			if (slot && slot->fd == host_fd)
				break;
			slot = NULL;
		}
		if (slot) {
			request.fd = host_fd;
			request.events = slot->events;
			request.cpu = cpu;
			request.vector = GFLUX_HOST_EVENT_VECTOR_BASE + index;
			RCU_INIT_POINTER(cpu_events->slots[index], NULL);
			spin_unlock_irqrestore(&cpu_events->lock, flags);
			break;
		}
		spin_unlock_irqrestore(&cpu_events->lock, flags);
	}
	if (!slot)
		return;

	gflux_host_dev_call_mm(GFLUX_DEV_IO_EVENT_UNBIND,
			       (unsigned long)&request);
	synchronize_rcu();
	spin_lock_irqsave(&cpu_events->lock, flags);
	__clear_bit(index, &cpu_events->used);
	spin_unlock_irqrestore(&cpu_events->lock, flags);
	kfree(slot);
}

int gflux_host_watch_register(struct gflux_host_watch *watch, int fd, unsigned int events)
{
	struct gflux_host_event bind = {
		.fd = fd, .events = events | GFLUX_HOST_EVENT_QUEUED,
		.cpu = 0, .vector = GFLUX_HOST_EVENT_VECTOR_BASE,
	};
	int ret;

	watch->fd = fd;
	atomic_set(&watch->ready, 0);
	init_waitqueue_head(&watch->wait);
	ret = xa_insert_irq(&gflux_host_watches, fd, watch, GFP_KERNEL);
	if (ret)
		return ret;
	ret = gflux_host_dev_call_mm(GFLUX_DEV_IO_EVENT_BIND, (unsigned long)&bind);
	if (ret < 0)
		xa_erase_irq(&gflux_host_watches, fd);
	return ret;
}

int gflux_host_watch_arm(struct gflux_host_watch *watch, unsigned int events)
{
	struct gflux_ready_event arm = { .fd = watch->fd, .events = events };

	return gflux_host_dev_call_mm(GFLUX_DEV_IO_EVENT_ARM, (unsigned long)&arm);
}

void gflux_host_watch_unregister(struct gflux_host_watch *watch)
{
	struct gflux_host_event bind = { .fd = watch->fd };

	gflux_host_dev_call_mm(GFLUX_DEV_IO_EVENT_UNBIND, (unsigned long)&bind);
	xa_erase_irq(&gflux_host_watches, watch->fd);
}

static void gflux_dispatch_watches(void)
{
	struct gflux_ready_batch batch;
	struct gflux_host_watch *watch;
	unsigned long flags;
	int i, n;

	/* Erase and fd reuse must wait for any batch already in flight. */
	xa_lock_irqsave(&gflux_host_watches, flags);
	n = gflux_host_dev_call_mm(GFLUX_DEV_IO_EVENT_TAKE, (unsigned long)&batch);
	for (i = 0; i < n; i++) {
		unsigned int mask = batch.records[i].events;

		if (mask & (EPOLLIN | EPOLLRDNORM))
			mask |= EPOLLIN | EPOLLRDNORM;
		if (mask & (EPOLLOUT | EPOLLWRNORM))
			mask |= EPOLLOUT | EPOLLWRNORM;
		watch = xa_load(&gflux_host_watches, batch.records[i].fd);
		if (watch) {
			atomic_or(mask, &watch->ready);
			wake_up_interruptible_poll(&watch->wait, mask);
		}
	}
	xa_unlock_irqrestore(&gflux_host_watches, flags);
}

/**
 * gflux_host_event_dispatch - run the handler bound to @vector
 * @vector: pending vector taken by gflux_take_events()
 *
 * Called from gflux_dispatch_vector() in interrupt context. The pending word
 * was cleared by xchg before the bits were dispatched, so a fresh post of
 * this vector is already pending again and must not be cleared here. The slot
 * is read under RCU; unbind waits for readers before it frees the slot.
 */
void gflux_host_event_dispatch(unsigned int vector)
{
	struct gflux_host_event_cpu *cpu_events;
	struct gflux_host_event_slot *slot;
	unsigned int index;

	if (vector < GFLUX_HOST_EVENT_VECTOR_BASE ||
	    vector >= GFLUX_HOST_EVENT_VECTOR_BASE +
			      GFLUX_HOST_EVENT_VECTOR_COUNT)
		return;

	index = vector - GFLUX_HOST_EVENT_VECTOR_BASE;
	if (!index && !smp_processor_id()) {
		gflux_dispatch_watches();
		return;
	}
	cpu_events = this_cpu_ptr(&gflux_host_event_cpus);
	rcu_read_lock();
	slot = rcu_dereference(cpu_events->slots[index]);
	if (slot && slot->handler)
		slot->handler(slot->data);
	rcu_read_unlock();
}
