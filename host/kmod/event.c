// SPDX-License-Identifier: GPL-2.0
/*
 * Host descriptor readiness to guest event vectors.
 *
 * A binding holds a reference on a host file of the calling host process and
 * a wait entry on every queue the file's poll registers. The wake callback
 * runs under the queue lock in atomic context: it makes the bound vector
 * pending on the guest CPU and kicks that CPU's host thread, which leaves
 * HALT or stops the application at its next entry.
 *
 * The guest owns vector allocation and the descriptor: it unbinds before
 * closing the descriptor. Because the module holds its own file reference, a
 * descriptor closed while bound stays alive until unbind or context release.
 * Task-owned wait queues can disappear earlier and notify us via POLLFREE.
 *
 * Locking and lifetime:
 * - table->lock serializes bind, unbind, and table counters.
 * - table->ready_lock (IRQ-safe) serializes queued readiness masks and the
 *   table->ready list; it nests inside table->lock and wait-queue locks.
 * - gflux_host_event_arm() looks up entries in table->bindings under RCU;
 *   unbind removes wait queues, transitions state to UNBOUND under ready_lock,
 *   and frees the entry via kfree_rcu().
 */
#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <gflux/abi.h>

#include "mm.h"
#include "vcpu.h"

/* Wait queues one file poll may register; more is refused. */
#define GFLUX_HOST_EVENT_QUEUES 4

/* Bit n of struct gflux_thread_state.pending is guest vector n. */
#define GFLUX_HOST_EVENT_VECTORS BITS_PER_LONG

/*
 * Binding lifecycle state (stored in entry->state):
 *   BINDING    - vfs_poll() in progress; wakes must not raise the vCPU yet.
 *   EARLY_WAKE - dedicated wake arrived during vfs_poll(); bind replays it.
 *   ACTIVE     - bound and eligible for wakes and arming.
 *   UNBOUND    - detached from wait queues; no further wakes or arming allowed.
 */
enum gflux_event_state {
	GFLUX_EVENT_BINDING = 0,
	GFLUX_EVENT_EARLY_WAKE,
	GFLUX_EVENT_ACTIVE,
	GFLUX_EVENT_UNBOUND,
};

struct gflux_host_event_entry {
	struct gflux_host_event_table *queue;
	struct list_head ready;
	/* Queued-mode per-event-bit state; protected by queue->ready_lock. */
	__poll_t pending, armed, deferred;
	u32 fd;
	u32 events;
	unsigned int vector;
	struct gflux_vcpu *vcpu;
	struct file *file;
	poll_table pt;
	unsigned int nr_queues;
	bool queue_overflow;
	atomic_t state;
	wait_queue_head_t *queues[GFLUX_HOST_EVENT_QUEUES];
	wait_queue_entry_t wait[GFLUX_HOST_EVENT_QUEUES];
	struct rcu_head rcu;
};

void gflux_host_events_init(struct gflux_mm_ctx *ctx)
{
	mutex_init(&ctx->host_events.lock);
	xa_init(&ctx->host_events.bindings);
	INIT_LIST_HEAD(&ctx->host_events.ready);
	spin_lock_init(&ctx->host_events.ready_lock);
}

/*
 * POLLIN and POLLOUT are also woken through their normal-data bits, and ERR
 * and HUP are reported whatever the requested events.
 */
static __poll_t gflux_host_event_wake_mask(u32 events)
{
	__poll_t mask = events | EPOLLERR | EPOLLHUP;

	if (events & POLLIN)
		mask |= EPOLLRDNORM;
	if (events & POLLOUT)
		mask |= EPOLLWRNORM;
	return mask;
}

static bool gflux_host_event_queue_locked(struct gflux_host_event_entry *entry,
					  __poll_t mask)
{
	struct gflux_host_event_table *queue = entry->queue;
	bool kick;

	lockdep_assert_held(&queue->ready_lock);
	if (mask & EPOLLRDNORM)
		mask |= EPOLLIN;
	if (mask & EPOLLWRNORM)
		mask |= EPOLLOUT;
	mask &= entry->events | EPOLLERR | EPOLLHUP;
	/* Keep an edge that races the guest's EAGAIN and rearm. */
	entry->deferred |= mask & ~entry->armed;
	mask &= entry->armed;
	kick = mask && list_empty(&queue->ready);
	if (mask) {
		entry->armed &= ~mask;
		if (!entry->pending)
			list_add_tail(&entry->ready, &queue->ready);
		entry->pending |= mask;
	}
	return kick;
}

static void gflux_host_event_post(struct gflux_host_event_entry *entry, __poll_t mask)
{
	struct gflux_host_event_table *queue = entry->queue;
	unsigned long flags;

	mask &= gflux_host_event_wake_mask(entry->events);
	if (!mask)
		return;
	if (queue) {
		bool kick;

		spin_lock_irqsave(&queue->ready_lock, flags);
		kick = gflux_host_event_queue_locked(entry, mask);
		spin_unlock_irqrestore(&queue->ready_lock, flags);
		if (!kick)
			return;
	} else {
		int state = atomic_read(&entry->state);

		if (unlikely(state != GFLUX_EVENT_ACTIVE)) {
			/*
			 * Suppress wakes during vfs_poll() and record that one
			 * fired so bind replays it. If bind activated the entry
			 * concurrently, cmpxchg returns ACTIVE and we raise now.
			 */
			if (state != GFLUX_EVENT_BINDING ||
			    atomic_cmpxchg(&entry->state, GFLUX_EVENT_BINDING,
					   GFLUX_EVENT_EARLY_WAKE) != GFLUX_EVENT_ACTIVE)
				return;
		}
	}
	gflux_vcpu_raise(entry->vcpu, entry->vector);
}

static int gflux_host_event_wake(wait_queue_entry_t *wait, unsigned int mode,
				 int sync, void *key)
{
	struct gflux_host_event_entry *entry = wait->private;
	__poll_t mask = key_to_poll(key);

	/*
	 * signalfd waits on the polling task's sighand. Its wait queue can
	 * disappear while the file is still open. The callback holds the queue
	 * lock; publish NULL only after the last entry access.
	 */
	if (mask & POLLFREE) {
		unsigned int i = wait - entry->wait;

		list_del_init(&wait->entry);
		smp_store_release(&entry->queues[i], NULL);
		return 0;
	}
	/* An unkeyed wake is a hint to retry the requested nonblocking I/O. */
	gflux_host_event_post(entry, mask ? mask : entry->events);
	return 0;
}

/* poll_table callback: add the entry to each queue the file's poll waits on. */
static void gflux_host_event_add_queue(struct file *file,
				       wait_queue_head_t *queue, poll_table *pt)
{
	struct gflux_host_event_entry *entry =
		container_of(pt, struct gflux_host_event_entry, pt);
	unsigned int i;

	for (i = 0; i < entry->nr_queues; i++)
		if (READ_ONCE(entry->queues[i]) == queue)
			return;
	if (entry->nr_queues == GFLUX_HOST_EVENT_QUEUES) {
		entry->queue_overflow = true;
		return;
	}
	entry->queues[entry->nr_queues] = queue;
	add_wait_queue(queue, &entry->wait[entry->nr_queues]);
	entry->nr_queues++;
}

static void gflux_host_event_remove_queues(struct gflux_host_event_entry *entry)
{
	unsigned int i;

	/*
	 * wake_up_pollfree() requires an RCU grace period before freeing the
	 * queue. If it races the load, remove_wait_queue() serializes with the
	 * callback and safely handles an already empty list node.
	 */
	rcu_read_lock();
	for (i = 0; i < entry->nr_queues; i++) {
		wait_queue_head_t *queue = smp_load_acquire(&entry->queues[i]);

		if (queue)
			remove_wait_queue(queue, &entry->wait[i]);
	}
	rcu_read_unlock();
	entry->nr_queues = 0;
	if (entry->queue) {
		unsigned long flags;

		spin_lock_irqsave(&entry->queue->ready_lock, flags);
		atomic_set(&entry->state, GFLUX_EVENT_UNBOUND);
		entry->armed = 0;
		entry->pending = 0;
		list_del_init(&entry->ready);
		spin_unlock_irqrestore(&entry->queue->ready_lock, flags);
	} else {
		atomic_set(&entry->state, GFLUX_EVENT_UNBOUND);
	}
}

static int gflux_host_event_from_arg(struct gflux_host_event *event,
				     unsigned long arg)
{
	if (copy_from_user(event, (const void __user *)arg, sizeof(*event)))
		return -EFAULT;
	return 0;
}

static int gflux_host_event_validate(const struct gflux_host_event *event)
{
	/* ERR and HUP are always delivered, so a caller may request them. */
	if (!event->events ||
	    (event->events & ~(u32)(POLLIN | POLLOUT | POLLPRI | POLLERR | POLLHUP)))
		return -EINVAL;
	if (event->fd > INT_MAX || event->vector >= GFLUX_HOST_EVENT_VECTORS)
		return -EINVAL;
	return 0;
}

int gflux_host_event_bind(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_host_event event;
	struct gflux_host_event_entry *entry;
	struct gflux_host_event_table *table = &ctx->host_events;
	bool queued;
	struct gflux_vcpu *vcpu;
	struct file *file;
	__poll_t mask;
	unsigned int i;
	int ret;

	ret = gflux_host_event_from_arg(&event, arg);
	if (ret)
		return ret;
	queued = event.events & GFLUX_HOST_EVENT_QUEUED;
	event.events &= ~GFLUX_HOST_EVENT_QUEUED;
	ret = gflux_host_event_validate(&event);
	if (ret)
		return ret;
	vcpu = xa_load(&ctx->vcpus, event.cpu);
	if (!vcpu)
		return -EINVAL;

	entry = kzalloc(sizeof(*entry), GFP_KERNEL_ACCOUNT);
	if (!entry)
		return -ENOMEM;
	INIT_LIST_HEAD(&entry->ready);
	atomic_set(&entry->state, GFLUX_EVENT_BINDING);
	entry->queue = queued ? table : NULL;
	entry->fd = event.fd;
	entry->events = event.events;
	entry->vector = event.vector;
	entry->vcpu = vcpu;
	init_poll_funcptr(&entry->pt, gflux_host_event_add_queue);
	/* Drivers may register a queue only for the events the caller wants. */
	entry->pt._key = event.events;
	for (i = 0; i < GFLUX_HOST_EVENT_QUEUES; i++) {
		init_waitqueue_func_entry(&entry->wait[i], gflux_host_event_wake);
		entry->wait[i].private = entry;
	}

	mutex_lock(&table->lock);
	if (queued ? table->queued >= rlimit(RLIMIT_NOFILE) :
	    table->dedicated >= GFLUX_HOST_EVENTS_MAX) {
		ret = -ENOSPC;
		goto out;
	}
	if (queued && table->queued &&
	    (table->cpu != event.cpu || table->vector != event.vector)) {
		ret = -EINVAL;
		goto out;
	}
	if (xa_load(&table->bindings, entry->fd)) {
		ret = -EEXIST;
		goto out;
	}
	file = fget(entry->fd);
	if (!file) {
		ret = -EBADF;
		goto out;
	}
	if (!file_can_poll(file)) {
		ret = -EINVAL;
		goto out_file;
	}
	ret = xa_reserve(&table->bindings, entry->fd, GFP_KERNEL_ACCOUNT);
	if (ret)
		goto out_file;
	entry->file = file;
	mask = vfs_poll(file, &entry->pt);
	if (entry->queue_overflow) {
		ret = -ENOSPC;
		goto out_queues;
	}
	if (!entry->nr_queues) {
		/* Without a queue the binding could never observe a wake. */
		ret = -EINVAL;
		goto out_queues;
	}
	/* Reservation holds the slot under table->lock, so store cannot allocate. */
	WARN_ON_ONCE(xa_is_err(xa_store(&table->bindings, entry->fd, entry, GFP_NOWAIT)));
	if (queued) {
		unsigned long flags;
		bool kick;

		table->cpu = event.cpu;
		table->vector = event.vector;
		table->queued++;
		spin_lock_irqsave(&table->ready_lock, flags);
		atomic_set(&entry->state, GFLUX_EVENT_ACTIVE);
		entry->armed = entry->events | EPOLLERR | EPOLLHUP;
		mask = (mask & gflux_host_event_wake_mask(entry->events)) | entry->deferred;
		entry->deferred = 0;
		kick = mask && gflux_host_event_queue_locked(entry, mask);
		spin_unlock_irqrestore(&table->ready_lock, flags);
		if (kick)
			gflux_vcpu_raise(entry->vcpu, entry->vector);
	} else {
		table->dedicated++;
		if (atomic_xchg(&entry->state, GFLUX_EVENT_ACTIVE) == GFLUX_EVENT_EARLY_WAKE)
			mask |= entry->events;
		gflux_host_event_post(entry, mask);
	}
	mutex_unlock(&table->lock);
	return 0;

out_queues:
	xa_release(&table->bindings, entry->fd);
	gflux_host_event_remove_queues(entry);
out_file:
	fput(file);
out:
	mutex_unlock(&table->lock);
	kfree(entry);
	return ret;
}

int gflux_host_event_unbind(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_host_event event;
	struct gflux_host_event_entry *entry;
	struct gflux_host_event_table *table = &ctx->host_events;
	int ret;

	ret = gflux_host_event_from_arg(&event, arg);
	if (ret)
		return ret;
	mutex_lock(&table->lock);
	entry = xa_erase(&table->bindings, event.fd);
	if (entry) {
		gflux_host_event_remove_queues(entry);
		if (entry->queue)
			table->queued--;
		else
			table->dedicated--;
	}
	mutex_unlock(&table->lock);
	if (!entry)
		return -ENOENT;
	fput(entry->file);
	kfree_rcu(entry, rcu);
	return 0;
}

/*
 * An edge while disarmed is returned directly to the caller. Otherwise
 * the next matching wake enqueues the fd and posts the interrupt.
 */
int gflux_host_event_arm(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_host_event_table *table = &ctx->host_events;
	struct gflux_host_event_entry *entry;
	struct gflux_ready_event req;
	unsigned long flags;
	int ret = -EINVAL;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	/* RCU keeps entry alive across concurrent unbind until ready_lock sees UNBOUND. */
	rcu_read_lock();
	entry = xa_load(&table->bindings, req.fd);
	if (entry && entry->queue && !(req.events & ~entry->events)) {
		spin_lock_irqsave(&table->ready_lock, flags);
		if (atomic_read(&entry->state) == GFLUX_EVENT_ACTIVE) {
			ret = entry->deferred & req.events;
			entry->deferred &= ~req.events;
			entry->armed |= req.events & ~ret;
		}
		spin_unlock_irqrestore(&table->ready_lock, flags);
	}
	rcu_read_unlock();
	return ret;
}

/*
 * Consume one batch per interrupt. If more records remain, post their
 * vector again rather than monopolising the guest CPU in its IRQ handler.
 */
int gflux_host_event_take(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_ready_batch batch;
	struct gflux_ready_batch __user *out = (void __user *)arg;
	struct gflux_host_event_table *table = &ctx->host_events;
	struct gflux_host_event_entry *entry;
	unsigned long flags;
	unsigned int n = 0;
	struct gflux_vcpu *next = NULL;
	unsigned int vector = 0;

	spin_lock_irqsave(&table->ready_lock, flags);
	while (!list_empty(&table->ready)) {
		entry = list_first_entry(&table->ready, struct gflux_host_event_entry, ready);
		if (n == ARRAY_SIZE(batch.records)) {
			next = entry->vcpu;
			vector = entry->vector;
			break;
		}
		list_del_init(&entry->ready);
		batch.records[n].fd = entry->fd;
		batch.records[n++].events = entry->pending;
		entry->deferred &= ~entry->pending;
		entry->pending = 0;
	}
	spin_unlock_irqrestore(&table->ready_lock, flags);
	if (next)
		gflux_vcpu_raise(next, vector);
	if (!n)
		return 0;
	if (copy_to_user(out, &batch, n * sizeof(batch.records[0])))
		return -EFAULT;
	return n;
}

/* Drop every binding of a context before its host threads are released. */
void gflux_host_event_destroy(struct gflux_mm_ctx *ctx)
{
	struct gflux_host_event_entry *entry;
	unsigned long fd;

	xa_for_each(&ctx->host_events.bindings, fd, entry) {
		gflux_host_event_remove_queues(entry);
		fput(entry->file);
		kfree(entry);
	}
	xa_destroy(&ctx->host_events.bindings);
}
