// SPDX-License-Identifier: GPL-2.0
/*
 * Host side of the switcher: per-CPU loading of a host thread's switcher
 * state, guest events, and the lifetime of a host thread's switcher state.
 *
 * A registered host thread keeps the switcher's SYSCALL entry and IDT loaded
 * on its CPU while it is scheduled; a preempt notifier restores the host ones
 * whenever another task runs. The guest kernel then enters and leaves its
 * application through switcher_entry.S without a host system call.
 *
 * Ownership: only the host thread itself writes its state page through the
 * switcher; other CPUs touch the page only through atomic bit operations on
 * pending.
 */
#define pr_fmt(fmt) "gflux: " fmt

#include <linux/context_tracking.h>
#include <linux/hrtimer.h>
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <asm/desc.h>
#include <asm/msr.h>
#include <asm/processor-flags.h>
#include <asm/tlbflush.h>
#include <asm/trapnr.h>

#include "mm.h"
#include "switcher.h"
#include "symbols.h"

static_assert(offsetof(struct gflux_switcher_cpu, in_app) == SW_IN_APP);
static_assert(offsetof(struct gflux_switcher_cpu, flush) == SW_FLUSH);
static_assert(offsetof(struct gflux_switcher_cpu, state) == SW_STATE);
static_assert(offsetof(struct gflux_switcher_cpu, user_cr3) == SW_USER_CR3);
static_assert(offsetof(struct gflux_switcher_cpu, host_cr3) == SW_HOST_CR3);
static_assert(offsetof(struct gflux_switcher_cpu, scratch) == SW_SCRATCH);
static_assert(offsetof(struct gflux_switcher_cpu, self) == SW_SELF);
static_assert(offsetof(struct gflux_switcher_cpu, iret) + sizeof_field(struct gflux_switcher_cpu, iret) == SW_IRET_END);
static_assert(offsetof(struct gflux_thread_state, frame.r11) == ST_R11);
static_assert(offsetof(struct gflux_thread_state, frame.cx) == ST_CX);
static_assert(offsetof(struct gflux_thread_state, frame.ip) == ST_IP);
static_assert(offsetof(struct gflux_thread_state, frame.flags) == ST_FLAGS);
static_assert(offsetof(struct gflux_thread_state, frame.sp) == ST_SP);
static_assert(offsetof(struct gflux_thread_state, frame.fsbase) == ST_FRAME_TOP);
static_assert(offsetof(struct gflux_thread_state, frame.fsbase) == ST_FSBASE);
static_assert(offsetof(struct gflux_thread_state, frame.gsbase) == ST_GSBASE);
static_assert(offsetof(struct gflux_thread_state, exit) == ST_EXIT);
static_assert(offsetof(struct gflux_thread_state, vector) == ST_VECTOR);
static_assert(offsetof(struct gflux_thread_state, error_code) == ST_ERROR);
static_assert(offsetof(struct gflux_thread_state, address) == ST_ADDRESS);
static_assert(offsetof(struct gflux_thread_state, pending) == ST_PENDING);
static_assert(offsetof(struct gflux_thread_state, kernel_entry) == ST_KERNEL_ENTRY);
static_assert(offsetof(struct gflux_thread_state, kernel_sp) == ST_KERNEL_SP);
static_assert(offsetof(struct gflux_thread_state, kernel_fsbase) == ST_KERNEL_FSBASE);
static_assert(offsetof(struct gflux_thread_state, kernel_gsbase) == ST_KERNEL_GSBASE);
static_assert(offsetof(struct gflux_thread_state, publish.count) == ST_PUBLISH_COUNT);
static_assert(sizeof(struct gflux_thread_state) <= PAGE_SIZE);
static_assert(GFLUX_EXIT_SYSCALL == SW_EXIT_SYSCALL);
static_assert(GFLUX_EXIT_EXCEPTION == SW_EXIT_EXCEPTION);
static_assert(GFLUX_EXIT_EVENT == SW_EXIT_EVENT);

DEFINE_PER_CPU_ALIGNED(struct gflux_switcher_cpu, gflux_switcher_cpu);
/* Host IDT entry of each vector, for events the switcher does not handle. */
unsigned long gflux_switcher_host_vectors[256];
/* Host SYSCALL entry, the same on every CPU. */
unsigned long gflux_host_lstar;
/* CR3_NOFLUSH when the CPU uses PCIDs, else 0. */
unsigned long gflux_switcher_noflush;
/* 64 minus the number of significant virtual address bits. */
u8 gflux_switcher_va_shift;

/* Frees host threads; destroyed at module exit after the last one. */
static struct workqueue_struct *gflux_switcher_wq;
static gate_desc gflux_switcher_idt[256] __aligned(PAGE_SIZE);
static struct desc_ptr gflux_switcher_idt_desc;
static struct desc_ptr gflux_host_idt_desc;

extern const char gflux_switcher_stubs[];
extern const char gflux_switcher_syscall[];

static void gate_set_offset(gate_desc *gate, unsigned long address)
{
	gate->offset_low = (u16)address;
	gate->offset_middle = (u16)(address >> 16);
	gate->offset_high = (u32)(address >> 32);
}

/*
 * The switcher shares the host GDT and TSS, and needs no other host change:
 * with KPTI off the application page table maps the same kernel half, and
 * with IA32 emulation off a compat SYSCALL cannot reach a host system call.
 */
int gflux_switcher_init(void)
{
	/* The compat SYSCALL target Linux installs when IA32 emulation is off. */
	unsigned long ignore_sysret = gflux_lookup_symbol("entry_SYSCALL32_ignore") ?:
				      gflux_lookup_symbol("ignore_sysret");
	unsigned long cstar, sysenter_cs;
	const gate_desc *table;
	int cpu, vector;

	if (boot_cpu_has(X86_FEATURE_PTI)) {
		pr_err("switcher requires the host kernel booted with pti=off\n");
		return -EOPNOTSUPP;
	}
	/*
	 * A 32-bit code segment must not reach a host system call. With IA32
	 * emulation off Linux points SYSENTER at an invalid segment (#GP) and, on
	 * CPUs that implement compat SYSCALL, CSTAR at a stub returning -ENOSYS;
	 * Intel CPUs raise #UD for compat SYSCALL.
	 */
	rdmsrl(MSR_IA32_SYSENTER_CS, sysenter_cs);
	rdmsrl(MSR_CSTAR, cstar);
	if (sysenter_cs != GDT_ENTRY_INVALID_SEG ||
	    (boot_cpu_data.x86_vendor != X86_VENDOR_INTEL && cstar != ignore_sysret)) {
		pr_err("switcher requires the host kernel booted with ia32_emulation=0\n");
		return -EOPNOTSUPP;
	}
	if (!boot_cpu_has(X86_FEATURE_FSGSBASE)) {
		pr_err("switcher requires FSGSBASE\n");
		return -EOPNOTSUPP;
	}

	store_idt(&gflux_host_idt_desc);
	/* With FRED the host delivers events without the IDT and LSTAR. */
	if (!gflux_host_idt_desc.address) {
		pr_err("switcher requires an IDT-based host kernel (boot with fred=off)\n");
		return -EOPNOTSUPP;
	}
	rdmsrl(MSR_LSTAR, gflux_host_lstar);
	if (cpu_feature_enabled(X86_FEATURE_PCID))
		gflux_switcher_noflush = X86_CR3_PCID_NOFLUSH;
	gflux_switcher_va_shift = 64 - (__VIRTUAL_MASK_SHIFT + 1);

	table = (const gate_desc *)gflux_host_idt_desc.address;
	for (vector = 0; vector < 256; vector++) {
		gate_desc gate = table[vector];

		gflux_switcher_host_vectors[vector] = gate_offset(&gate);
		/* The stubs keep each gate's IST stack. */
		if (vector != X86_TRAP_NMI && vector != X86_TRAP_DF)
			gate_set_offset(&gate, (unsigned long)gflux_switcher_stubs +
					       vector * SW_STUB_SIZE);
		/* Only INT3 and INTO may be raised by ring 3 directly. */
		if (vector != X86_TRAP_BP && vector != X86_TRAP_OF)
			gate.bits.dpl = 0;
		gflux_switcher_idt[vector] = gate;
	}
	gflux_switcher_idt_desc.size = sizeof(gflux_switcher_idt) - 1;
	gflux_switcher_idt_desc.address = (unsigned long)gflux_switcher_idt;
	for_each_possible_cpu(cpu)
		per_cpu(gflux_switcher_cpu, cpu).self = per_cpu_ptr(&gflux_switcher_cpu, cpu);
	gflux_switcher_wq = alloc_workqueue("gflux_switcher", 0, 0);
	if (!gflux_switcher_wq)
		return -ENOMEM;
	preempt_notifier_inc();
	return 0;
}

void gflux_switcher_exit(void)
{
	destroy_workqueue(gflux_switcher_wq);
	preempt_notifier_dec();
}

/* Point this CPU at thread's application page table. Interrupts disabled. */
static void gflux_switcher_set_user(struct gflux_thread *thread)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

	sw->user_cr3 = thread->user_cr3;
	sw->aspace = thread->aspace;
	/* PCID 0 may hold translations of another application page table. */
	sw->flush = 1;
}

/* Make the loaded state of this CPU belong to thread. Interrupts disabled. */
static void gflux_switcher_load(struct gflux_thread *thread)
{
	this_cpu_write(gflux_switcher_cpu.state, thread->state);
	this_cpu_write(gflux_switcher_cpu.thread, thread);
	gflux_switcher_set_user(thread);
	wrmsrl(MSR_LSTAR, (unsigned long)gflux_switcher_syscall);
	asm volatile("lidt %0" : : "m"(gflux_switcher_idt_desc));
}

static void gflux_switcher_unload(void)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

	asm volatile("lidt %0" : : "m"(gflux_host_idt_desc));
	wrmsrl(MSR_LSTAR, gflux_host_lstar);
	sw->state = NULL;
	sw->user_cr3 = 0;
	sw->aspace = NULL;
	sw->thread = NULL;
}

static void gflux_thread_free(struct work_struct *work)
{
	struct gflux_thread *thread = container_of(work, struct gflux_thread, free);

	/* irq_work touches its flags after the callback dropped a reference. */
	irq_work_sync(&thread->dead);
	put_task_struct(thread->task);
	gflux_publish_reserve_free(&thread->reserve);
	unpin_user_page(thread->page);
	kfree(thread);
	/* Module exit waits for this work item before the text goes away. */
	module_put(THIS_MODULE);
}

static void gflux_thread_put(struct gflux_thread *thread)
{
	if (refcount_dec_and_test(&thread->refs))
		queue_work(gflux_switcher_wq, &thread->free);
}

/* The scheduler holds its runqueue lock; drop the task's reference later. */
static void gflux_thread_dead(struct irq_work *work)
{
	gflux_thread_put(container_of(work, struct gflux_thread, dead));
}

static void gflux_thread_sched_in(struct preempt_notifier *notifier, int cpu)
{
	struct gflux_thread *thread = container_of(notifier, struct gflux_thread, notifier);
	unsigned long flags;

	/* Release IPIs every CPU after setting released; see gflux_thread_release(). */
	local_irq_save(flags);
	if (!READ_ONCE(thread->released))
		gflux_switcher_load(thread);
	local_irq_restore(flags);
}

static void gflux_thread_sched_out(struct preempt_notifier *notifier,
				   struct task_struct *next)
{
	struct gflux_thread *thread = container_of(notifier, struct gflux_thread, notifier);

	if (this_cpu_read(gflux_switcher_cpu.state) == thread->state)
		gflux_switcher_unload();
	if (READ_ONCE(current->__state) == TASK_DEAD)
		irq_work_queue(&thread->dead);
}

static struct preempt_ops gflux_thread_preempt_ops = {
	.sched_in = gflux_thread_sched_in,
	.sched_out = gflux_thread_sched_out,
};

/*
 * Make the host thread notice a newly pending event: wake it from HALT, or
 * interrupt the CPU it runs on so that the application stops.
 */
static void gflux_thread_kick(struct gflux_thread *thread)
{
	if (!wake_up_process(thread->task))
		kick_process(thread->task);
}

static enum hrtimer_restart gflux_thread_timer(struct hrtimer *timer)
{
	struct gflux_thread *thread = container_of(timer, struct gflux_thread, timer);

	set_bit(GFLUX_IRQ_VECTOR_TIMER, (unsigned long *)&thread->state->pending);
	gflux_thread_kick(thread);
	return HRTIMER_NORESTART;
}

int gflux_thread_register(struct gflux_mm_ctx *ctx, unsigned long state)
{
	struct gflux_host_thread *host_thread = gflux_host_thread_register(ctx);
	struct gflux_thread *thread;
	struct page *page;
	int err;

	if (IS_ERR(host_thread))
		return PTR_ERR(host_thread);
	if (host_thread->thread || !PAGE_ALIGNED(state))
		return -EINVAL;
	/* A task registers once, in one context: the loaded state would be its own. */
	if (raw_cpu_read(gflux_switcher_cpu.state))
		return -EBUSY;
	if (pin_user_pages_fast(state, 1, FOLL_WRITE | FOLL_LONGTERM, &page) != 1)
		return -EFAULT;
	thread = kzalloc(sizeof(*thread), GFP_KERNEL);
	if (!thread) {
		unpin_user_page(page);
		return -ENOMEM;
	}
	/* The preempt notifier outlives the context while the task lives. */
	__module_get(THIS_MODULE);
	/* One reference for the context, one for the host task. */
	refcount_set(&thread->refs, 2);
	thread->page = page;
	thread->state = page_address(page);
	thread->task = get_task_struct(current);
	thread->ctx = ctx;
	hrtimer_init(&thread->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
	thread->timer.function = gflux_thread_timer;
	init_irq_work(&thread->dead, gflux_thread_dead);
	INIT_WORK(&thread->free, gflux_thread_free);
	preempt_notifier_init(&thread->notifier, &gflux_thread_preempt_ops);
	err = xa_insert(&ctx->guest_cpus, thread->state->cpu, thread, GFP_KERNEL);
	if (err) {
		put_task_struct(thread->task);
		unpin_user_page(page);
		kfree(thread);
		module_put(THIS_MODULE);
		return err;
	}
	host_thread->thread = thread;
	preempt_disable();
	preempt_notifier_register(&thread->notifier);
	local_irq_disable();
	gflux_switcher_load(thread);
	local_irq_enable();
	preempt_enable();
	return 0;
}

static void gflux_thread_unload(void *state)
{
	if (this_cpu_read(gflux_switcher_cpu.state) == state)
		gflux_switcher_unload();
}

/*
 * The context drops its reference before it releases the guest processes.
 * The host thread stops using the switcher at once wherever it runs; its
 * notifier stays registered until the task is dead, unless the thread
 * releases itself.
 */
void gflux_thread_release(struct gflux_thread *thread)
{
	WRITE_ONCE(thread->released, true);
	hrtimer_cancel(&thread->timer);
	/*
	 * A CPU in sched_in either saw released before loading, or loaded with
	 * interrupts off and takes this IPI afterwards.
	 */
	on_each_cpu(gflux_thread_unload, thread->state, true);
	if (thread->task == current) {
		preempt_disable();
		preempt_notifier_unregister(&thread->notifier);
		preempt_enable();
		gflux_thread_put(thread);
	}
	gflux_thread_put(thread);
}

/*
 * Called by the host thread when it switches guest processes: the next entry
 * runs the application on aspace, which the caller keeps alive until the
 * next switch.
 */
void gflux_thread_set_aspace(struct gflux_thread *thread, struct gflux_aspace *aspace)
{
	unsigned long flags;

	thread->aspace = aspace;
	thread->user_cr3 = aspace ? __sme_pa(aspace->root) : 0;
	local_irq_save(flags);
	if (this_cpu_read(gflux_switcher_cpu.state) == thread->state)
		gflux_switcher_set_user(thread);
	local_irq_restore(flags);
}

/* SYSCALL left hardware IRQs disabled, but host entry bookkeeping still
 * describes userspace. Only the publication itself runs with RCU watching.
 */
void noinstr gflux_switcher_publish(u32 count)
{
	struct gflux_switcher_cpu *sw = raw_cpu_ptr(&gflux_switcher_cpu);
	struct gflux_thread *thread = sw->thread;

	lockdep_hardirqs_off(_RET_IP_);
	user_exit_irqoff();
	instrumentation_begin();
	trace_hardirqs_off_finish();
	gflux_pte_publish_run(thread->ctx, sw->aspace, &thread->reserve,
			      &sw->state->publish, count);
	trace_hardirqs_on_prepare();
	lockdep_hardirqs_on_prepare();
	instrumentation_end();
	user_enter_irqoff();
	lockdep_hardirqs_on(_RET_IP_);
}

struct gflux_thread *gflux_current_thread(struct gflux_mm_ctx *ctx)
{
	struct gflux_host_thread *host_thread =
		xa_load(&ctx->host_threads, (unsigned long)task_pid(current));

	return host_thread ? host_thread->thread : NULL;
}

/* Wait in the host until a guest event is pending, like KVM's halt. */
long gflux_thread_halt(struct gflux_mm_ctx *ctx)
{
	struct gflux_thread *thread = gflux_current_thread(ctx);

	if (!thread)
		return -EINVAL;
	for (;;) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (READ_ONCE(thread->state->pending) || signal_pending(current))
			break;
		schedule();
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

/* Post a guest vector to another guest CPU and make its host thread notice. */
long gflux_thread_post(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_thread *target = xa_load(&ctx->guest_cpus, (u32)arg);
	unsigned int vector = arg >> 32;

	if (!target || vector >= BITS_PER_LONG)
		return -EINVAL;
	set_bit(vector, (unsigned long *)&target->state->pending);
	gflux_thread_kick(target);
	return 0;
}

/* Arm the guest clock event of the calling host thread. */
long gflux_thread_timer_set(struct gflux_mm_ctx *ctx, unsigned long ns)
{
	struct gflux_thread *thread = gflux_current_thread(ctx);

	if (!thread)
		return -EINVAL;
	if (ns)
		hrtimer_start(&thread->timer, ns_to_ktime(ns), HRTIMER_MODE_REL_PINNED_HARD);
	else
		hrtimer_try_to_cancel(&thread->timer);
	return 0;
}

static bool gflux_switcher_uses(int cpu, void *aspace)
{
	return READ_ONCE(per_cpu(gflux_switcher_cpu, cpu).aspace) == aspace;
}

static void gflux_switcher_flush_local(void *unused)
{
	this_cpu_write(gflux_switcher_cpu.flush, 1);
}

/*
 * Host TLB shootdowns follow the host's loaded mm, which an application page
 * table never is. After revoking shadow PTEs, interrupt every CPU that may run
 * it and wait: the interrupt stops the application, and the next entry
 * flushes its PCID.
 */
void gflux_switcher_flush(struct gflux_aspace *aspace)
{
	on_each_cpu_cond(gflux_switcher_uses, gflux_switcher_flush_local, aspace, true);
}
