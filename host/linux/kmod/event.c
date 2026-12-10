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
 * descriptor closed while bound stays alive, with its wait queues, until the
 * guest unbinds it or the context is released.
 *
 * A binding is keyed by the descriptor number the calling host process sees.
 * A context holds at most GFLUX_HOST_EVENTS_MAX bindings.
 */
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <gflux/linux/abi.h>

#include "mm.h"
#include "switcher.h"

/* Wait queues one file poll may register; more is refused. */
#define GFLUX_HOST_EVENT_QUEUES 4

/* Bit n of struct gflux_thread_state.pending is guest vector n. */
#define GFLUX_HOST_EVENT_VECTORS 64

struct gflux_host_event_entry {
	struct list_head link;
	u32 fd;
	u32 events;
	unsigned int vector;
	struct gflux_thread *thread;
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

static int gflux_host_event_wake(wait_queue_entry_t *wait, unsigned int mode,
				 int sync, void *key)
{
	struct gflux_host_event_entry *entry = wait->private;
	__poll_t events = key_to_poll(key);

	/* No key: the queue woke without naming an event, so let the guest look. */
	if (events && !(events & gflux_host_event_wake_mask(entry->events)))
		return 0;
	gflux_thread_raise(entry->thread, entry->vector);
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
		if (entry->queues[i] == queue)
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

	for (i = 0; i < entry->nr_queues; i++)
		remove_wait_queue(entry->queues[i], &entry->wait[i]);
	entry->nr_queues = 0;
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
	struct gflux_host_event_entry *entry, *other;
	struct gflux_thread *thread;
	struct file *file;
	__poll_t mask;
	unsigned int i;
	int ret;

	ret = gflux_host_event_from_arg(&event, arg);
	if (ret)
		return ret;
	ret = gflux_host_event_validate(&event);
	if (ret)
		return ret;
	thread = xa_load(&ctx->guest_cpus, event.cpu);
	if (!thread)
		return -EINVAL;

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return -ENOMEM;
	INIT_LIST_HEAD(&entry->link);
	entry->fd = event.fd;
	entry->events = event.events;
	entry->vector = event.vector;
	entry->thread = thread;
	init_poll_funcptr(&entry->pt, gflux_host_event_add_queue);
	/* Drivers may register a queue only for the events the caller wants. */
	entry->pt._key = event.events;
	for (i = 0; i < GFLUX_HOST_EVENT_QUEUES; i++) {
		init_waitqueue_func_entry(&entry->wait[i], gflux_host_event_wake);
		entry->wait[i].private = entry;
	}

	mutex_lock(&ctx->host_events.lock);
	if (ctx->host_events.count == GFLUX_HOST_EVENTS_MAX) {
		ret = -ENOSPC;
		goto out;
	}
	list_for_each_entry(other, &ctx->host_events.list, link) {
		if (other->fd == entry->fd) {
			ret = -EEXIST;
			goto out;
		}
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
	list_add_tail(&entry->link, &ctx->host_events.list);
	ctx->host_events.count++;
	/* Close the race between the guest's readiness check and registration. */
	if (mask & gflux_host_event_wake_mask(entry->events))
		gflux_thread_raise(entry->thread, entry->vector);
	mutex_unlock(&ctx->host_events.lock);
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
	struct gflux_host_event_entry *entry, *found = NULL;
	int ret;

	ret = gflux_host_event_from_arg(&event, arg);
	if (ret)
		return ret;

	mutex_lock(&ctx->host_events.lock);
	list_for_each_entry(entry, &ctx->host_events.list, link) {
		if (entry->fd == event.fd) {
			found = entry;
			break;
		}
	}
	if (found) {
		list_del(&found->link);
		ctx->host_events.count--;
	}
	mutex_unlock(&ctx->host_events.lock);
	if (!found)
		return -ENOENT;
	gflux_host_event_remove_queues(found);
	fput(found->file);
	kfree(found);
	return 0;
}

/* Drop every binding of a context before its host threads are released. */
void gflux_host_event_destroy(struct gflux_mm_ctx *ctx)
{
	struct gflux_host_event_entry *entry, *next;

	mutex_lock(&ctx->host_events.lock);
	list_for_each_entry_safe(entry, next, &ctx->host_events.list, link) {
		list_del(&entry->link);
		ctx->host_events.count--;
		gflux_host_event_remove_queues(entry);
		fput(entry->file);
		kfree(entry);
	}
	mutex_unlock(&ctx->host_events.lock);
}
