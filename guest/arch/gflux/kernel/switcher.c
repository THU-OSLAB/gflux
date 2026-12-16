// SPDX-License-Identifier: GPL-2.0
/*
 * Guest side of the host switcher.
 *
 * Returning to the application stores its registers in this CPU's state
 * page. When the application stops, the switcher resumes the guest at
 * gflux_kernel_entry with the page saying why (system call, exception, or an
 * interrupt) and holding its registers. Guest events (timer, IPIs, device
 * interrupts) arrive as bits in the same page; the guest takes them when the
 * application stops, when it halts, and when it re-enables interrupts.
 */
#include <linux/entry-common.h>
#include <linux/export.h>
#include <linux/hardirq.h>
#include <linux/irq.h>
#include <linux/kconfig.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <linux/unroll.h>

#include <asm/fpu.h>
#include <asm/host_dev.h>
#include <asm/irq_regs.h>
#include <asm/mmu.h>
#include <asm/switcher.h>
#include <asm/syscall.h>
#include <asm/trap_pf.h>
#include <asm/trapnr.h>

#include <gflux/switcher.h>

static DEFINE_PER_CPU(const struct gflux_tag_hints *, tag_hints);
union gflux_thread_page gflux_thread_pages[NR_CPUS] __page_aligned_bss;

static_assert(sizeof(struct pt_regs) == offsetof(struct gflux_user_frame, gsbase));

/*
 * The frame is 21 words, copied on every application entry and exit. Word
 * moves avoid a string instruction's startup cost; the single-copy accesses
 * keep the compiler from turning the loop back into a memcpy() call.
 */
static __always_inline void gflux_frame_load(struct pt_regs *regs,
					     const struct gflux_user_frame *frame)
{
	const unsigned long *src = (const unsigned long *)frame;
	unsigned long *dst = (unsigned long *)regs;
	unsigned int i;

	unrolled_full
	for (i = 0; i < sizeof(*regs) / sizeof(long); i++)
		dst[i] = READ_ONCE(src[i]);
}

static __always_inline void gflux_frame_store(struct gflux_user_frame *frame,
					      const struct pt_regs *regs)
{
	const unsigned long *src = (const unsigned long *)regs;
	unsigned long *dst = (unsigned long *)frame;
	unsigned int i;

	unrolled_full
	for (i = 0; i < sizeof(*regs) / sizeof(long); i++)
		WRITE_ONCE(dst[i], src[i]);
}

/* Bind a secondary CPU to its state page before it enables interrupts. */
void gflux_thread_state_attach(int cpu)
{
	this_cpu_write(tls_pcpu.thread_state, &gflux_thread_pages[cpu].state);
}

/* Register this CPU's state page and map the module's tag hints. */
void gflux_thread_state_init(int cpu)
{
	struct gflux_thread_state *state = &gflux_thread_pages[cpu].state;
	long addr;

	state->cpu = cpu;
	state->kernel_entry = (unsigned long)gflux_kernel_entry;
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_THREAD_STATE, (unsigned long)state))
		panic("cannot register the thread state of CPU %d", cpu);
	addr = host_map_readonly(gflux_host_dev_fd, PAGE_SIZE);
	if (IS_ERR_VALUE(addr))
		panic("cannot map tag hints: %ld", addr);
	per_cpu(tag_hints, cpu) = (const struct gflux_tag_hints *)addr;
}

void gflux_unmap_tag_hints(void)
{
	int cpu;

	/* Drop the VMAs' device references after every CPU has stopped. */
	for_each_online_cpu(cpu)
		host_munmap((unsigned long)per_cpu(tag_hints, cpu), PAGE_SIZE);
}

static void post_vector(int cpu, unsigned int vector)
{
	if (cpu == smp_processor_id())
		set_bit(vector, (unsigned long *)&this_cpu_read(tls_pcpu.thread_state)->pending);
	else if (gflux_host_dev_call_mm(GFLUX_DEV_IO_POST, ((u64)vector << 32) | cpu))
		panic("cannot post vector %u to CPU %d", vector, cpu);
}

/* Queued host signals are drained by the SIGNAL vector on this CPU. */
void gflux_defer_signal_delivery(int cpu)
{
	post_vector(cpu, GFLUX_IRQ_VECTOR_SIGNAL);
}

void gflux_send_ipi(int cpu, int ipi)
{
	post_vector(cpu, GFLUX_IRQ_VECTOR_IPI + ipi);
}

/* Run every pending guest vector as an interrupt of the context in regs. */
static void gflux_take_events(struct pt_regs *regs)
{
	struct gflux_thread_state *state = this_cpu_read(tls_pcpu.thread_state);
	unsigned long pending;

	while ((pending = xchg(&state->pending, 0))) {
		unsigned int vector;

		for_each_set_bit(vector, &pending, BITS_PER_LONG)
			gflux_dispatch_vector(regs, vector);
	}
}

/*
 * Interrupts re-enabled in the guest kernel with events pending: take them
 * here, as the hardware would at the next instruction boundary.
 */
static void gflux_irq_enable_pending(void)
{
	struct pt_regs regs = {};
	irqentry_state_t irq_state;

	regs.ip = _RET_IP_;
	regs.sp = current_stack_pointer;
	regs.flags = X86_EFLAGS_IF;
	this_cpu_write(tls_pcpu.irq_enabled, 0);
	/* Full interrupt entry: idle may still be outside RCU here. */
	irq_state = irqentry_enter(&regs);
	gflux_take_events(&regs);
	irqentry_exit(&regs, irq_state);
	this_cpu_write(tls_pcpu.irq_enabled, 1);
}

noinstr void gflux_relax_events(void)
{
	if (unlikely(this_cpu_read(tls_pcpu.irq_enabled) &&
		     READ_ONCE(this_cpu_read(tls_pcpu.thread_state)->pending)))
		gflux_irq_enable_pending();
}
EXPORT_SYMBOL(gflux_relax_events);

noinstr unsigned long arch_local_save_flags(void)
{
	return this_cpu_read(tls_pcpu.irq_enabled);
}

noinstr void arch_local_irq_disable(void)
{
	this_cpu_write(tls_pcpu.irq_enabled, 0);
	barrier();
}

noinstr void arch_local_irq_enable(void)
{
	barrier();
	this_cpu_write(tls_pcpu.irq_enabled, 1);
	if (unlikely(READ_ONCE(this_cpu_read(tls_pcpu.thread_state)->pending)))
		gflux_irq_enable_pending();
}

/*
 * A guest CPU with nothing to run waits for the host to post an event. The
 * host returns with the guest interrupt flag enabled, as the hardware would
 * after HLT.
 */
void arch_cpu_idle(void)
{
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_HALT, 0))
		panic("guest CPU halt failed");
	raw_local_irq_enable();
}

/* The FPU registers hold the application's state until guest code needs them. */
void gflux_fpu_save(struct task_struct *task)
{
	if (!test_ti_thread_flag(task_thread_info(task), TIF_NEED_FPU_LOAD) &&
	    test_ti_thread_flag(task_thread_info(task), TIF_USER)) {
		save_xstate_full(task_xstate(task));
		set_ti_thread_flag(task_thread_info(task), TIF_NEED_FPU_LOAD);
	}
}

static void gflux_user_trap(struct pt_regs *regs, unsigned long vector,
			    unsigned long error)
{
	void __user *ip = (void __user *)regs->ip;

	switch (vector) {
	case X86_TRAP_DE:
		force_sig_fault(SIGFPE, FPE_INTDIV, ip);
		break;
	case X86_TRAP_DB:
		force_sig_fault(SIGTRAP, TRAP_TRACE, ip);
		break;
	case X86_TRAP_BP:
		/* INT3 reports the address after the breakpoint. */
		force_sig_fault(SIGTRAP, SI_KERNEL, ip);
		break;
	case X86_TRAP_UD:
		force_sig_fault(SIGILL, ILL_ILLOPN, ip);
		break;
	case X86_TRAP_MF:
	case X86_TRAP_XF:
		force_sig_fault(SIGFPE, FPE_FLTINV, ip);
		break;
	case X86_TRAP_AC:
		force_sig_fault(SIGBUS, BUS_ADRALN, ip);
		break;
	case X86_TRAP_SS:
	case X86_TRAP_NP:
		force_sig(SIGBUS);
		break;
	default:
		force_sig(SIGSEGV);
		break;
	}
}

/* A collision with a long-lived address space can use a second tag.
 * A stale snapshot only affects replacement, never translation validity.
 */
static u32 choose_tag(u32 key)
{
	const struct gflux_tag_hints *hints = this_cpu_read(tag_hints);
	u32 nr = READ_ONCE(hints->nr_tags);
	u32 primary, second, owner;

	if (!nr)
		return 0;
	primary = key % nr;
	owner = READ_ONCE(hints->owner[primary]);
	if (owner == key)
		return primary;
	second = (primary + 1) % nr;
	if (READ_ONCE(hints->owner[second]) == key || owner)
		return second;
	return primary;
}

/*
 * Save this CPU's acknowledgement before guest interrupts can migrate the
 * task, then hand the application's publication batch to the module.
 */
static void publish_mappings(struct gflux_thread_state *state)
{
	struct gflux_run_publish *run = &current->thread.publish;
	u32 key = current->mm->context.aspace_id;

	if (key != state->root_id) {
		state->root_id = key;
		state->tag_hint = choose_tag(key);
	}
	state->publish.retry = 0;
	if (run->count) {
		state->publish.aspace_id = run->aspace_id;
		state->publish.epoch = run->epoch;
		memcpy(state->publish.entries, run->entries,
		       run->count * sizeof(run->entries[0]));
	}
	state->publish.count = run->count;
	run->count = 0;
}

void gflux_record_publish_retry_range(unsigned long va, unsigned long nr)
{
	struct thread_struct *thread = &current->thread;

	if (thread->nr_publish_retries >= ARRAY_SIZE(thread->publish_retries))
		return;
	thread->publish_retries[thread->nr_publish_retries++] =
		(struct gflux_retry_range) { .va = va, .nr = nr };
}

static void record_publish_retries(const struct gflux_run_publish *run)
{
	unsigned int i;

	if (!run->retry)
		return;
	for (i = 0; i < ARRAY_SIZE(run->entries); i++) {
		if (run->retry & BIT(i))
			gflux_record_publish_retry_range(run->entries[i].va,
							 run->entries[i].nr);
	}
}

/* Retry by resampling the current PTE, not by replaying the batch. */
static bool take_publish_retry(unsigned long address)
{
	struct thread_struct *thread = &current->thread;
	unsigned int i;

	for (i = 0; i < thread->nr_publish_retries; i++) {
		struct gflux_retry_range *entry = &thread->publish_retries[i];

		if (address >= entry->va &&
		    ((address - entry->va) >> PAGE_SHIFT) < entry->nr) {
			*entry = thread->publish_retries[--thread->nr_publish_retries];
			return true;
		}
	}
	return false;
}

/*
 * Store the application registers of the current task in this CPU's state
 * page and return the page for gflux_run_user().
 */
static struct gflux_thread_state *gflux_user_resume(struct pt_regs *regs)
{
	struct gflux_thread_state *state = this_cpu_read(tls_pcpu.thread_state);

	/* Interrupts stay off until the application traps back. */
	this_cpu_write(tls_pcpu.irq_enabled, 0);
	gflux_restore_user_fpstate(read_thread_flags());
	gflux_frame_store(&state->frame, regs);
	state->frame.gsbase = current->thread.gsbase;
	state->kernel_sp = this_cpu_read(tls_pcpu.stack_top) - sizeof(struct pt_regs);
	publish_mappings(state);
	return state;
}

/*
 * Entered from gflux_kernel_entry on the task's kernel stack with regs at its
 * top. Handle why the context stopped and return the state page that resumes
 * it. gflux_kernel_entry then enters the application.
 */
asmlinkage struct gflux_thread_state *gflux_user_exit(struct pt_regs *regs)
{
	struct gflux_thread_state *state = this_cpu_read(tls_pcpu.thread_state);
	unsigned long exit = state->exit;

	/* Entering from the application disables interrupts, as a trap gate would. */
	this_cpu_write(tls_pcpu.irq_enabled, 0);
	gflux_frame_load(regs, &state->frame);
	regs->umode = 1;
	current->thread.regs = regs;
	current->thread.gsbase = state->frame.gsbase;
	/* gflux_fpu_save() stores the application's registers when guest code needs them. */
	clear_thread_flag(TIF_NEED_FPU_LOAD);
	record_publish_retries(&state->publish);

	switch (exit) {
	case GFLUX_EXIT_SYSCALL:
		regs->orig_ax = regs->ax;
		gflux_user_syscall(regs);
		break;
	case GFLUX_EXIT_EXCEPTION: {
		unsigned long address = state->address;
		unsigned int vector = state->vector;
		unsigned long error = state->error_code;
		bool slow = vector == X86_TRAP_PF && take_publish_retry(address);

		irqentry_enter_from_user_mode(regs);
		local_irq_enable();
		if (vector == X86_TRAP_PF)
			gflux_user_page_fault(regs, address, error, slow);
		else
			gflux_user_trap(regs, vector, error);
		local_irq_disable();
		irqentry_exit_to_user_mode(regs);
		break;
	}
	case GFLUX_EXIT_EVENT:
		irqentry_enter_from_user_mode(regs);
		gflux_take_events(regs);
		irqentry_exit_to_user_mode(regs);
		break;
	}
	gflux_flush_pending_pte_ops();
	return gflux_user_resume(regs);
}

/* Resume the application of the current task with the registers in regs. */
__noreturn void syscall_ret_to_user(struct pt_regs *regs)
{
	gflux_flush_pending_pte_ops();
	gflux_run_user(gflux_user_resume(regs));
}
