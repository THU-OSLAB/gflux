// SPDX-License-Identifier: GPL-2.0
/* Shared thread-state page, pending vectors and host-event control. */
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <gflux/linux/abi.h>
#include "switcher.h"
#include "entry/syscall.h"

/* Defer the last task reference until after schedule-out. */
static struct workqueue_struct *gflux_vcpu_reaper;

int __init gflux_vcpu_init(void)
{
	int err = gflux_syscall_init();

	if (err)
		return err;
	gflux_vcpu_reaper = alloc_workqueue("gflux_vcpu", WQ_MEM_RECLAIM, 0);
	if (!gflux_vcpu_reaper)
		return -ENOMEM;
	preempt_notifier_inc();
	return 0;
}

void gflux_vcpu_exit(void)
{
	destroy_workqueue(gflux_vcpu_reaper);
	preempt_notifier_dec();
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

	gflux_vcpu_unload(vcpu);
	if (READ_ONCE(current->__state) == TASK_DEAD)
		irq_work_queue(&vcpu->dead);
}

static struct preempt_ops gflux_vcpu_preempt_ops = {
	.sched_in = vcpu_sched_in,
	.sched_out = vcpu_sched_out,
};

static void gflux_vcpu_start(struct gflux_vcpu *vcpu)
{
	lockdep_assert_preemption_disabled();
	preempt_notifier_register(&vcpu->notifier);
	vcpu_sched_in(&vcpu->notifier, smp_processor_id());
}

static void gflux_vcpu_stop(struct gflux_vcpu *vcpu)
{
	unsigned long flags;

	lockdep_assert_preemption_disabled();
	local_irq_save(flags);
	gflux_vcpu_unload(vcpu);
	preempt_notifier_unregister(&vcpu->notifier);
	local_irq_restore(flags);
}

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

static struct gflux_vcpu *gflux_vcpu_alloc(struct gflux_mm_ctx *ctx, unsigned long state)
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
	BUILD_BUG_ON(sizeof(*vcpu->hints) > PAGE_SIZE);
	vcpu->hints = (void *)get_zeroed_page(GFP_KERNEL);
	if (!vcpu->hints) {
		unpin_user_page(page);
		kfree(vcpu);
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

static void gflux_vcpu_free_state(struct gflux_vcpu *vcpu)
{
	hrtimer_cancel(&vcpu->timer);
	put_task_struct(vcpu->task);
	unpin_user_page(vcpu->page);
	free_page((unsigned long)vcpu->hints);
	kfree(vcpu);
}

static void gflux_vcpu_free(struct work_struct *work)
{
	struct gflux_vcpu *vcpu = container_of(work, struct gflux_vcpu, free);

	/* irq_work touches its flags after the callback dropped a reference. */
	irq_work_sync(&vcpu->dead);
	gflux_vcpu_free_state(vcpu);
	/* Module exit waits for this work item before the text goes away. */
	module_put(THIS_MODULE);
}

static void gflux_vcpu_put(struct gflux_vcpu *vcpu)
{
	if (refcount_dec_and_test(&vcpu->refs))
		queue_work(gflux_vcpu_reaper, &vcpu->free);
}

/* The scheduler holds its runqueue lock; drop the task's reference later. */
static void gflux_vcpu_dead(struct irq_work *work)
{
	gflux_vcpu_put(container_of(work, struct gflux_vcpu, dead));
}

static int gflux_vcpu_register(struct gflux_mm_ctx *ctx, unsigned long state)
{
	struct gflux_vcpu *vcpu;
	int err;

	if (raw_cpu_read(gflux_switcher_cpu.vcpu))
		return -EBUSY;
	vcpu = gflux_vcpu_alloc(ctx, state);
	if (IS_ERR(vcpu))
		return PTR_ERR(vcpu);
	/* The preempt notifier outlives the context while the task lives. */
	__module_get(THIS_MODULE);
	/* One reference for the context, one for the host task. */
	refcount_set(&vcpu->refs, 2);
	init_irq_work(&vcpu->dead, gflux_vcpu_dead);
	INIT_WORK(&vcpu->free, gflux_vcpu_free);
	err = xa_insert(&ctx->vcpus, vcpu->state->cpu, vcpu, GFP_KERNEL);
	if (err) {
		gflux_vcpu_free_state(vcpu);
		module_put(THIS_MODULE);
		return err;
	}
	preempt_disable();
	gflux_vcpu_start(vcpu);
	preempt_enable();
	return 0;
}

/*
 * The context drops its reference before it releases the guest processes.
 * The host thread stops using the switcher at once wherever it runs; its
 * notifier stays registered until the task is dead, unless the thread
 * releases itself.
 */
void gflux_vcpu_release(struct gflux_vcpu *vcpu)
{
	WRITE_ONCE(vcpu->released, true);
	hrtimer_cancel(&vcpu->timer);
	/*
	 * A CPU in sched_in either saw released before loading, or loaded with
	 * interrupts off and takes this IPI afterwards.
	 */
	on_each_cpu(gflux_vcpu_unload, vcpu, true);
	if (vcpu->task == current) {
		preempt_disable();
		gflux_vcpu_stop(vcpu);
		preempt_enable();
		gflux_vcpu_put(vcpu);
	}
	gflux_vcpu_put(vcpu);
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
	if (ns && (ns < GFLUX_TIMER_MIN_NS || ns > GFLUX_TIMER_MAX_NS))
		return -ERANGE;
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
