// SPDX-License-Identifier: GPL-2.0
/* Shared thread-state page, pending vectors and host-event control. */
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <gflux/linux/abi.h>
#include "vcpu.h"
#include "entry/cpu_regs.h"
#include "entry/pks.h"
#include "entry/syscall.h"

/* Both backends defer the last task reference until after schedule-out. */
struct workqueue_struct *gflux_vcpu_reaper;

int __init gflux_vcpu_init(void)
{
	int err = gflux_syscall_init();

	if (err)
		return err;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	if (IS_ENABLED(CONFIG_RING2) || IS_ENABLED(CONFIG_GFLUX_PKS)) {
		err = gflux_cr4_resolve();
		if (err)
			return err;
	}
#endif
	if (IS_ENABLED(CONFIG_GFLUX_PKS)) {
		err = gflux_pks_init();
		if (err)
			return err;
	}
	gflux_vcpu_reaper = alloc_workqueue("gflux_vcpu", WQ_MEM_RECLAIM, 0);
	if (!gflux_vcpu_reaper) {
		if (IS_ENABLED(CONFIG_GFLUX_PKS))
			gflux_pks_exit();
		return -ENOMEM;
	}
	preempt_notifier_inc();
	return 0;
}

void gflux_vcpu_exit(void)
{
	destroy_workqueue(gflux_vcpu_reaper);
	preempt_notifier_dec();
	if (IS_ENABLED(CONFIG_GFLUX_PKS))
		gflux_pks_exit();
}

static void vcpu_sched_in(struct preempt_notifier *notifier, int cpu)
{
	struct gflux_vcpu *vcpu = container_of(notifier, struct gflux_vcpu, notifier);
	unsigned long flags;

	local_irq_save(flags);
	gflux_vcpu_load(vcpu);
	local_irq_restore(flags);
}

static void vcpu_sched_out(struct preempt_notifier *notifier, struct task_struct *next)
{
	struct gflux_vcpu *vcpu = container_of(notifier, struct gflux_vcpu, notifier);

	gflux_vcpu_unload(vcpu, next);
	if (READ_ONCE(current->__state) == TASK_DEAD)
		irq_work_queue(&vcpu->dead);
}

static struct preempt_ops gflux_vcpu_preempt_ops = {
	.sched_in = vcpu_sched_in,
	.sched_out = vcpu_sched_out,
};

void gflux_vcpu_start(struct gflux_vcpu *vcpu)
{
	lockdep_assert_preemption_disabled();
	preempt_notifier_register(&vcpu->notifier);
	vcpu_sched_in(&vcpu->notifier, smp_processor_id());
}

void gflux_vcpu_stop(struct gflux_vcpu *vcpu)
{
	unsigned long flags;

	lockdep_assert_preemption_disabled();
	local_irq_save(flags);
	gflux_vcpu_unload(vcpu, NULL);
	preempt_notifier_unregister(&vcpu->notifier);
	local_irq_restore(flags);
}

#ifdef CONFIG_RING2
/* The scheduler has selected next under the runqueue lock. Only the
 * task itself can register or unregister its preempt notifier.
 */
bool gflux_next_vcpu(struct task_struct *next)
{
	struct preempt_notifier *notifier;

	hlist_for_each_entry(notifier, &next->preempt_notifiers, link)
		if (notifier->ops == &gflux_vcpu_preempt_ops)
			return true;
	return false;
}
#endif

void gflux_vcpus_init(struct gflux_mm_ctx *ctx)
{
	xa_init(&ctx->vcpus);
	mutex_init(&ctx->host_events.lock);
	xa_init(&ctx->host_events.bindings);
	INIT_LIST_HEAD(&ctx->host_events.ready);
	spin_lock_init(&ctx->host_events.ready_lock);
}

/*
 * Make the host thread notice a newly pending event: wake it from HALT, or
 * interrupt the CPU it runs on so that the application stops.
 */
static void gflux_vcpu_kick(struct gflux_vcpu *vcpu)
{
	if (!wake_up_process(vcpu->task))
		kick_process(vcpu->task);
}

/* Raise vector on a guest CPU from any context and wake its host thread. */
void gflux_vcpu_raise(struct gflux_vcpu *vcpu, unsigned int vector)
{
	set_bit(vector, (unsigned long *)&vcpu->state->pending);
	gflux_vcpu_kick(vcpu);
}

static enum hrtimer_restart gflux_vcpu_timer(struct hrtimer *timer)
{
	struct gflux_vcpu *vcpu = container_of(timer, struct gflux_vcpu, timer);

	gflux_vcpu_raise(vcpu, GFLUX_IRQ_VECTOR_TIMER);
	return HRTIMER_NORESTART;
}

struct gflux_vcpu *gflux_vcpu_alloc(struct gflux_mm_ctx *ctx, unsigned long state)
{
	struct gflux_vcpu *vcpu;
	struct page *page;

	if (!PAGE_ALIGNED(state))
		return ERR_PTR(-EINVAL);
	if (pin_user_pages_fast(state, 1, FOLL_WRITE | FOLL_LONGTERM, &page) != 1)
		return ERR_PTR(-EFAULT);
	vcpu = kzalloc(sizeof(*vcpu), GFP_KERNEL);
	if (!vcpu) {
		unpin_user_page(page);
		return ERR_PTR(-ENOMEM);
	}
	vcpu->ctx = ctx;
	vcpu->page = page;
	vcpu->state = page_address(page);
	vcpu->task = get_task_struct(current);
	preempt_notifier_init(&vcpu->notifier, &gflux_vcpu_preempt_ops);
	hrtimer_init(&vcpu->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
	vcpu->timer.function = gflux_vcpu_timer;
	return vcpu;
}

void gflux_vcpu_free_state(struct gflux_vcpu *vcpu)
{
	hrtimer_cancel(&vcpu->timer);
	put_task_struct(vcpu->task);
	unpin_user_page(vcpu->page);
	kfree(vcpu);
}

/* Wait in the host until a guest event is pending, like KVM's halt. */
static long gflux_vcpu_halt(struct gflux_mm_ctx *ctx)
{
	struct gflux_vcpu *vcpu = gflux_current_vcpu(ctx);

	if (!vcpu)
		return -EINVAL;
	for (;;) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (READ_ONCE(vcpu->state->pending) || signal_pending(current))
			break;
		schedule();
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

/* Post a guest vector to another guest CPU and make its host thread notice. */
static long gflux_vcpu_post(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_vcpu *target = xa_load(&ctx->vcpus, (u32)arg);
	unsigned int vector = arg >> 32;

	if (!target || vector >= BITS_PER_LONG)
		return -EINVAL;
	gflux_vcpu_raise(target, vector);
	return 0;
}

/* Arm the guest clock event of the calling host thread. */
static long gflux_vcpu_timer_set(struct gflux_mm_ctx *ctx, unsigned long ns)
{
	struct gflux_vcpu *vcpu = gflux_current_vcpu(ctx);

	if (!vcpu)
		return -EINVAL;
	if (ns)
		hrtimer_start(&vcpu->timer, ns_to_ktime(ns), HRTIMER_MODE_REL_PINNED_HARD);
	else
		hrtimer_try_to_cancel(&vcpu->timer);
	return 0;
}

long gflux_vcpu_ioctl(struct gflux_mm_ctx *ctx, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case GFLUX_DEV_IO_THREAD_STATE:
		return gflux_vcpu_register(ctx, arg);
	case GFLUX_DEV_IO_HALT:
		return gflux_vcpu_halt(ctx);
	case GFLUX_DEV_IO_POST:
		return gflux_vcpu_post(ctx, arg);
	case GFLUX_DEV_IO_TIMER:
		return gflux_vcpu_timer_set(ctx, arg);
	case GFLUX_DEV_IO_EVENT_BIND:
		return gflux_host_event_bind(ctx, arg);
	case GFLUX_DEV_IO_EVENT_ARM:
		return gflux_host_event_arm(ctx, arg);
	case GFLUX_DEV_IO_EVENT_TAKE:
		return gflux_host_event_take(ctx, arg);
	case GFLUX_DEV_IO_EVENT_UNBIND:
		return gflux_host_event_unbind(ctx, arg);
	default:
		return -ENOTTY;
	}
}
