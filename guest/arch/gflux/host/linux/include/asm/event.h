/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_LINUX_HOST_EVENT_H
#define _ASM_GFLUX_LINUX_HOST_EVENT_H

#include <linux/types.h>
#include <linux/wait.h>

/*
 * Vectors for host descriptors whose readiness the module reports. Bit n of
 * these vectors is bit n of the switcher's 64-bit pending word, so the range
 * must avoid every fixed vector: the timer (1), queued host signals (2), the
 * IPI range (GFLUX_IRQ_VECTOR_IPI through GFLUX_IRQ_VECTOR_IPI + GFLUX_IPI_NR
 * - 1), the uos console vector (7) and the uos device range (8..39). Vectors
 * 40..63 are unassigned on both hosts; the linux host reserves them for
 * descriptors bound at run time.
 */
#define GFLUX_HOST_EVENT_VECTOR_BASE 40
#define GFLUX_HOST_EVENT_VECTOR_COUNT 24

/*
 * The caller owns a non-blocking descriptor. The module posts the vector from
 * its poll callback and @handler runs in guest interrupt context, so it must
 * not sleep: drain the descriptor until EAGAIN and wake the waiters.
 *
 * bind() and register() return the allocated vector or a negative errno.
 * register() installs @handler before the module accepts the vector, so no
 * event is lost between binding and the first dispatch. The caller serialises
 * bind() and unbind() of one descriptor; the handler must not call back into
 * this layer.
 */
int gflux_host_event_bind(int host_fd, unsigned int events);
int gflux_host_event_register(int host_fd, unsigned int events,
			      void (*handler)(void *), void *data);
void gflux_host_event_unbind(int host_fd);
/* Queued watches share one interrupt. ready contains hints for the next
 * nonblocking operation; clear its bit before I/O so a concurrent wake sticks.
 */
struct gflux_host_watch {
	int fd;
	atomic_t ready;
	wait_queue_head_t wait;
};

int gflux_host_watch_register(struct gflux_host_watch *watch, int fd, unsigned int events);
int gflux_host_watch_arm(struct gflux_host_watch *watch, unsigned int events);
void gflux_host_watch_unregister(struct gflux_host_watch *watch);
void gflux_host_event_dispatch(unsigned int vector);

#endif /* _ASM_GFLUX_LINUX_HOST_EVENT_H */
