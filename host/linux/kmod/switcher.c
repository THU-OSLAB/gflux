// SPDX-License-Identifier: GPL-2.0
/*
 * Run loop of a host thread: enter the application world, handle the exits
 * that belong to the host, and return the others to the guest kernel.
 *
 * Ownership: each host thread registers one state page. Only that host thread
 * runs or halts on it, so the run loop needs no lock; other CPUs touch the page
 * only through atomic bit operations on pending.
 */
#define pr_fmt(fmt) "gflux: " fmt

#include <linux/hrtimer.h>
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <asm/desc.h>
#include <linux/ptrace.h>
#include <asm/fpu/api.h>
#include <asm/msr.h>
#include <asm/processor-flags.h>
#include <asm/tlbflush.h>
#include <asm/trapnr.h>

#include "mm.h"
#include "switcher.h"
#include "symbols.h"

static_assert(offsetof(struct gflux_switcher_cpu, host_rsp) == SW_HOST_RSP);
static_assert(offsetof(struct gflux_switcher_cpu, host_cr3) == SW_HOST_CR3);
static_assert(offsetof(struct gflux_switcher_cpu, host_lstar) == SW_HOST_LSTAR);
static_assert(offsetof(struct gflux_switcher_cpu, user_cr3) == SW_USER_CR3);
static_assert(offsetof(struct gflux_switcher_cpu, frame_top) == SW_FRAME_TOP);
static_assert(offsetof(struct gflux_switcher_cpu, scratch) == SW_SCRATCH);
static_assert(offsetof(struct gflux_switcher_cpu, exit) == SW_EXIT);
static_assert(offsetof(struct gflux_switcher_cpu, vector) == SW_VECTOR);
static_assert(offsetof(struct gflux_switcher_cpu, error) == SW_ERROR);
static_assert(offsetof(struct gflux_switcher_cpu, address) == SW_ADDRESS);
static_assert(offsetof(struct gflux_switcher_cpu, user_mm) == SW_ADDRESS + 8);
static_assert(offsetof(struct gflux_switcher_cpu, host_idt) == SW_HOST_IDT);
static_assert(offsetof(struct gflux_switcher_cpu, user_idt) == SW_USER_IDT);
static_assert(offsetof(struct gflux_user_frame, fsbase) == SW_FRAME_REGS);
static_assert(GFLUX_EXIT_SYSCALL == SW_EXIT_SYSCALL);
static_assert(GFLUX_EXIT_EXCEPTION == SW_EXIT_EXCEPTION);

DEFINE_PER_CPU_ALIGNED(struct gflux_switcher_cpu, gflux_switcher_cpu);
/* Host IDT entry of each vector, for interrupts and ring-0 exceptions. */
unsigned long gflux_switcher_host_vectors[256];
static gate_desc gflux_switcher_idt[256] __aligned(PAGE_SIZE);

extern const char gflux_switcher_stubs[];

/* The application may set these flags; IF is always set, IOPL and VM never. */
#define GFLUX_USER_FLAGS (X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF | \
			  X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_TF | \
			  X86_EFLAGS_DF | X86_EFLAGS_OF | X86_EFLAGS_RF | \
			  X86_EFLAGS_AC | X86_EFLAGS_ID)

static void gate_set_offset(gate_desc *gate, unsigned long address)
{
	gate->offset_low = (u16)address;
	gate->offset_middle = (u16)(address >> 16);
	gate->offset_high = (u32)(address >> 32);
}

/*
 * The application world shares the host GDT and TSS, and needs no other
 * host change: with KPTI off its page table maps the same kernel half, and
 * with IA32 emulation off a compat SYSCALL cannot reach a host system call.
 */
int gflux_switcher_init(void)
{
	/* The compat SYSCALL target Linux installs when IA32 emulation is off. */
	unsigned long ignore_sysret = gflux_lookup_symbol("entry_SYSCALL32_ignore") ?:
				      gflux_lookup_symbol("ignore_sysret");
	struct desc_ptr host;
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

	store_idt(&host);
	/* With FRED the host delivers events without the IDT and LSTAR. */
	if (!host.address) {
		pr_err("switcher requires an IDT-based host kernel (boot with fred=off)\n");
		return -EOPNOTSUPP;
	}
	table = (const gate_desc *)host.address;
	for (vector = 0; vector < 256; vector++) {
		gate_desc gate = table[vector];

		gflux_switcher_host_vectors[vector] = gate_offset(&gate);
		if (vector != X86_TRAP_NMI && vector != X86_TRAP_DF &&
		    vector != X86_TRAP_MC)
			gate_set_offset(&gate, (unsigned long)gflux_switcher_stubs +
					       vector * SW_STUB_SIZE);
		/* Only INT3 and INTO may be raised by the application directly. */
		if (vector != X86_TRAP_BP && vector != X86_TRAP_OF)
			gate.bits.dpl = 0;
		gflux_switcher_idt[vector] = gate;
	}
	for_each_possible_cpu(cpu) {
		struct gflux_switcher_cpu *sw = per_cpu_ptr(&gflux_switcher_cpu, cpu);

		sw->user_idt.size = sizeof(gflux_switcher_idt) - 1;
		sw->user_idt.address = (unsigned long)gflux_switcher_idt;
	}
	return 0;
}

/*
 * Make the host thread notice a newly pending event: wake it from HALT, or
 * interrupt the CPU it runs on so that RUN leaves the application world.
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
	struct gflux_host_thread_mm *host_thread = gflux_host_thread_mm(ctx, 0);
	struct gflux_thread *thread;
	struct page *page;
	int err;

	if (IS_ERR(host_thread))
		return PTR_ERR(host_thread);
	if (host_thread->thread || !PAGE_ALIGNED(state))
		return -EINVAL;
	if (pin_user_pages_fast(state, 1, FOLL_WRITE | FOLL_LONGTERM, &page) != 1)
		return -EFAULT;
	thread = kzalloc(sizeof(*thread), GFP_KERNEL);
	if (!thread) {
		unpin_user_page(page);
		return -ENOMEM;
	}
	thread->page = page;
	thread->state = page_address(page);
	thread->task = get_task_struct(current);
	hrtimer_init(&thread->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
	thread->timer.function = gflux_thread_timer;
	err = xa_insert(&ctx->guest_cpus, thread->state->cpu, thread, GFP_KERNEL);
	if (err) {
		put_task_struct(thread->task);
		unpin_user_page(page);
		kfree(thread);
		return err;
	}
	host_thread->thread = thread;
	return 0;
}

void gflux_thread_release(struct gflux_thread *thread)
{
	hrtimer_cancel(&thread->timer);
	put_task_struct(thread->task);
	unpin_user_page(thread->page);
	kfree(thread);
}

static struct gflux_thread *gflux_current_thread(struct gflux_mm_ctx *ctx)
{
	struct gflux_host_thread_mm *host_thread =
		xa_load(&ctx->host_threads, (unsigned long)task_pid(current));

	return host_thread ? host_thread->thread : NULL;
}

/*
 * Enter the application once. Called with interrupts disabled; returns with
 * interrupts disabled after the application left the world.
 */
static void gflux_thread_enter(struct gflux_thread *thread, struct mm_struct *user_mm)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);
	struct gflux_user_frame *frame = &thread->state->frame;
	unsigned long guest_fs, guest_gs;
	struct pt_regs host_regs;

	sw->frame_top = (unsigned long)&frame->fsbase;
	/* PCID 0 is unused by Linux; writing it without NOFLUSH drops stale entries. */
	sw->user_cr3 = __sme_pa(user_mm->pgd);
	sw->host_cr3 = __read_cr3();
	if (cpu_feature_enabled(X86_FEATURE_PCID))
		sw->host_cr3 |= X86_CR3_PCID_NOFLUSH;
	frame->flags = (frame->flags & GFLUX_USER_FLAGS) | X86_EFLAGS_IF | X86_EFLAGS_FIXED;
	/* Every entry reloads CR3 with PCID 0 and no NOFLUSH, dropping old translations. */
	WRITE_ONCE(sw->user_mm, user_mm);

	/*
	 * The application uses this host thread's user FPU registers; a
	 * reschedule inside RUN may have left them to be reloaded lazily.
	 */
	if (test_thread_flag(TIF_NEED_FPU_LOAD))
		switch_fpu_return();
	/*
	 * An NMI from the application is handled by the host's NMI gate, which
	 * builds its frame where this ioctl's user registers live.
	 */
	host_regs = *current_pt_regs();
	rdmsrl(MSR_FS_BASE, guest_fs);
	rdmsrl(MSR_KERNEL_GS_BASE, guest_gs);
	wrmsrl(MSR_FS_BASE, frame->fsbase);
	wrmsrl(MSR_KERNEL_GS_BASE, frame->gsbase);
	gflux_switcher_enter();
	rdmsrl(MSR_FS_BASE, frame->fsbase);
	rdmsrl(MSR_KERNEL_GS_BASE, frame->gsbase);
	wrmsrl(MSR_FS_BASE, guest_fs);
	wrmsrl(MSR_KERNEL_GS_BASE, guest_gs);
	WRITE_ONCE(sw->user_mm, NULL);
	*current_pt_regs() = host_regs;
}

static bool gflux_switcher_uses(int cpu, void *user_mm)
{
	return READ_ONCE(per_cpu(gflux_switcher_cpu, cpu).user_mm) == user_mm;
}

static void gflux_switcher_left(void *unused)
{
}

/*
 * Host TLB shootdowns follow the host's loaded mm, which an application page
 * table never is. After changing user_mm, interrupt every CPU in the world on
 * it and wait: the interrupt ends the world, and the next entry flushes.
 */
void gflux_switcher_flush(struct mm_struct *user_mm)
{
	on_each_cpu_cond(gflux_switcher_uses, gflux_switcher_left, user_mm, true);
}

long gflux_thread_run(struct gflux_mm_ctx *ctx)
{
	struct gflux_host_thread_mm *host_thread =
		xa_load(&ctx->host_threads, (unsigned long)task_pid(current));
	struct gflux_thread *thread = host_thread ? host_thread->thread : NULL;
	struct gflux_thread_state *state;
	struct gflux_switcher_cpu *sw;
	struct mm_struct *user_mm;

	if (!thread || !host_thread->active || !host_thread->active->app_mm)
		return -EINVAL;
	user_mm = host_thread->active->app_mm;
	state = thread->state;
	for (;;) {
		if (signal_pending(current))
			return -EINTR;
		if (READ_ONCE(state->pending)) {
			state->exit = GFLUX_EXIT_EVENT;
			return 0;
		}
		cond_resched();

		local_irq_disable();
		if (need_resched() || signal_pending(current) ||
		    READ_ONCE(state->pending)) {
			local_irq_enable();
			continue;
		}
		if (!__is_canonical_address(state->frame.ip, __VIRTUAL_MASK_SHIFT + 1)) {
			/* IRET would fault in ring 0; report what the CPU reports. */
			local_irq_enable();
			state->exit = GFLUX_EXIT_EXCEPTION;
			state->vector = X86_TRAP_GP;
			state->error_code = 0;
			state->address = 0;
			return 0;
		}
		sw = this_cpu_ptr(&gflux_switcher_cpu);
		gflux_thread_enter(thread, user_mm);
		if (sw->exit == GFLUX_EXIT_EXCEPTION && sw->vector >= FIRST_EXTERNAL_VECTOR) {
			gflux_switcher_host_interrupt(gflux_switcher_host_vectors[sw->vector]);
			local_irq_enable();
			continue;
		}
		/* Another RUN may reuse this CPU's switcher state once IRQs are on. */
		state->exit = sw->exit;
		state->vector = sw->vector;
		state->error_code = sw->error;
		state->address = sw->address;
		local_irq_enable();
		return 0;
	}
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
