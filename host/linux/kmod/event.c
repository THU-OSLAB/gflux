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
 * A binding is keyed by the descriptor number the calling host process sees.
 * Dedicated vectors and queued readiness use the same wait-queue hooks.
 */
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <gflux/linux/abi.h>

#include "mm.h"
#include "vcpu.h"

/* Wait queues one file poll may register; more is refused. */
#define GFLUX_HOST_EVENT_QUEUES 4

/* Bit n of struct gflux_thread_state.pending is guest vector n. */
#define GFLUX_HOST_EVENT_VECTORS 64

struct gflux_host_event_entry {
	struct gflux_host_event_table *queue;
	struct list_head ready;
	__poll_t pending, armed, deferred;
	u32 fd;
	u32 events;
	unsigned int vector;
	struct gflux_vcpu *vcpu;
	struct file *file;
	poll_table pt;
	unsigned int nr_queues;
	bool queue_overflow;
	wait_queue_head_t *queues[GFLUX_HOST_EVENT_QUEUES];
	wait_queue_entry_t wait[GFLUX_HOST_EVENT_QUEUES];
};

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

static void gflux_host_event_post(struct gflux_host_event_entry *entry, __poll_t mask)
{
	struct gflux_host_event_table *queue = entry->queue;
	unsigned long flags;

	mask &= gflux_host_event_wake_mask(entry->events);
	if (!mask)
		return;
	if (queue) {
		bool kick;

		if (mask & EPOLLRDNORM)
			mask |= EPOLLIN;
		if (mask & EPOLLWRNORM)
			mask |= EPOLLOUT;
		mask &= entry->events | EPOLLERR | EPOLLHUP;
		spin_lock_irqsave(&queue->ready_lock, flags);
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
		spin_unlock_irqrestore(&queue->ready_lock, flags);
		if (!kick)
			return;
	}
	gflux_vcpu_raise(entry->vcpu, entry->vector);
}

static int gflux_host_event_wake(wait_queue_entry_t *wait, unsigned int mode,
				 int sync, void *key)
{
	struct gflux_host_event_entry *entry = wait->private;
	__poll_t mask = key_to_poll(key);

	/* signalfd waits on the polling task's sighand. Its wait queue
	 * can disappear while the file is still open. The callback holds
	 * the queue lock. Publish NULL only after the last entry access.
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

	/* wake_up_pollfree() requires an RCU grace period before freeing
	 * the queue. If it races the load, remove_wait_queue serializes
	 * with the callback and can remove an already empty list node.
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
		list_del_init(&entry->ready);
		spin_unlock_irqrestore(&entry->queue->ready_lock, flags);
	}
}

/*
 * The argument points into host-process memory: the guest kernel and this
 * process share an address space, so the pointer needs no user range check.
 * The access still has to be SMAP-safe and must report a bad pointer instead
 * of oopsing, which is what __get_user provides.
 */
static int gflux_host_event_from_arg(struct gflux_host_event *event,
				     unsigned long arg)
{
	const struct gflux_host_event __user *user =
		(const struct gflux_host_event __user *)arg;
	u32 fd, events, cpu, vector;

	if (!arg)
		return -EINVAL;
	if (__get_user(fd, &user->fd) || __get_user(events, &user->events) ||
	    __get_user(cpu, &user->cpu) || __get_user(vector, &user->vector))
		return -EFAULT;
	event->fd = fd;
	event->events = events;
	event->cpu = cpu;
	event->vector = vector;
	return 0;
}

static int gflux_host_event_validate(const struct gflux_host_event *event)
{
	/* ERR and HUP are always delivered, so a caller may request them. */
	if (!event->events ||
	    (event->events & ~(u32)(POLLIN | POLLOUT | POLLPRI | POLLERR | POLLHUP)))
		return -EINVAL;
	if (event->fd > INT_MAX || event->cpu >= nr_cpu_ids ||
	    event->vector >= GFLUX_HOST_EVENT_VECTORS)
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
	entry->queue = queued ? table : NULL;
	entry->fd = event.fd;
	entry->events = event.events;
	entry->armed = event.events | EPOLLERR | EPOLLHUP;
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
	ret = xa_insert(&table->bindings, entry->fd, entry, GFP_KERNEL_ACCOUNT);
	if (ret)
		goto out_queues;
	if (queued) {
		table->cpu = event.cpu;
		table->vector = event.vector;
		table->queued++;
	} else {
		table->dedicated++;
	}
	gflux_host_event_post(entry, mask);
	mutex_unlock(&table->lock);
	return 0;

out_queues:
	gflux_host_event_remove_queues(entry);
out_file:
	fput(file);
out:
	mutex_unlock(&ctx->host_events.lock);
	kfree(entry);
	return ret;
}

int gflux_host_event_unbind(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_host_event event;
	struct gflux_host_event_entry *entry;
	struct gflux_host_event_table *table = &ctx->host_events;
	unsigned long flags;
	int ret;

	ret = gflux_host_event_from_arg(&event, arg);
	if (ret)
		return ret;
	mutex_lock(&table->lock);
	/* Serialize with ARM's lookup. Drop the lock before removing
	 * wait entries because poll callbacks acquire it under queue locks.
	 */
	spin_lock_irqsave(&table->ready_lock, flags);
	entry = xa_erase(&table->bindings, event.fd);
	spin_unlock_irqrestore(&table->ready_lock, flags);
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
	kfree(entry);
	return 0;
}

/* An edge while disarmed is returned directly to the caller. Otherwise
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
	/* UNBIND erases under the same lock before releasing the entry. */
	spin_lock_irqsave(&table->ready_lock, flags);
	entry = xa_load(&table->bindings, req.fd);
	if (entry && entry->queue && !(req.events & ~entry->events)) {
		ret = entry->deferred & req.events;
		entry->deferred &= ~req.events;
		entry->armed |= req.events & ~ret;
	}
	spin_unlock_irqrestore(&table->ready_lock, flags);
	return ret;
}

/* Consume one batch per interrupt. If more records remain, post their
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
