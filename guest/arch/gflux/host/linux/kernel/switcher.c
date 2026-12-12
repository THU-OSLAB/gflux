// SPDX-License-Identifier: GPL-2.0
/*
 * Host/linux half of the guest switcher: state-page registration, event
 * posting, halt, the application publication that the host module's shadow
 * page table requires, and the host-specific entry lengths and exception-table
 * types used by the shared guest signal and exception code.
 */
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/smp.h>

#include <asm/extable.h>
#include <asm/mmu.h>
#include <asm/sighandling.h>
#include <linux/mman.h>

#include <asm/host_call.h>
#include <asm/host_dev.h>
#include <asm/switcher.h>
#include <gflux/linux/abi.h>

void gflux_host_state_register(struct gflux_thread_state *state)
{
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_THREAD_STATE, (unsigned long)state))
		panic("cannot register the thread state of CPU %d",
		      (int)state->cpu);
}

void gflux_host_post(int cpu, unsigned int vector)
{
	if (cpu == smp_processor_id())
		set_bit(vector, (unsigned long *)&this_cpu_read(tls_pcpu.thread_state)->pending);
	else if (gflux_host_dev_call_mm(GFLUX_DEV_IO_POST, ((u64)vector << 32) | cpu))
		panic("cannot post vector %u to CPU %d", vector, cpu);
}

void gflux_host_halt(void)
{
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_HALT, 0))
		panic("guest CPU halt failed");
}

void gflux_timer_set(u64 ns)
{
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_TIMER, ns))
		panic("cannot arm the guest timer");
}

/* Queued host signals are drained by the SIGNAL vector on this CPU. */
void gflux_defer_signal_delivery(int cpu)
{
	gflux_host_post(cpu, GFLUX_IRQ_VECTOR_SIGNAL);
}

/*
 * Save this CPU's acknowledgement before guest interrupts can migrate the
 * task, then hand the application's publication batch to the module.
 */
void gflux_host_publish(struct gflux_thread_state *state)
{
	struct gflux_run_publish *run = &current->thread.publish;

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
		(struct gflux_pte_op) {
			.va = va,
			.nr = nr,
			.kind = GFLUX_PTE_OP_MODIFY,
		};
}

void gflux_record_publish_retries(const struct gflux_run_publish *run)
{
	struct thread_struct *thread = &current->thread;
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
bool gflux_host_publish_retry(unsigned long address)
{
	struct thread_struct *thread = &current->thread;
	unsigned int i;

	for (i = 0; i < thread->nr_publish_retries; i++) {
		struct gflux_pte_op *entry = &thread->publish_retries[i];

		if (address >= entry->va &&
		    ((address - entry->va) >> PAGE_SHIFT) < entry->nr) {
			*entry = thread->publish_retries[--thread->nr_publish_retries];
			return true;
		}
	}
	return false;
}

void gflux_host_flush_pte_ops(void)
{
	gflux_flush_pending_pte_ops();
}

/*
 * Bytes to step the saved application IP back by so that a restarted system
 * call re-executes the instruction that entered the guest kernel: 2 for an
 * interrupt-vector entry and 7 for the raw syscall path.
 */
unsigned long gflux_host_restart_syscall_ip(const struct pt_regs *regs)
{
	return regs->irq_vector ? 2 : 7;
}

/* The linux host adds no exception-table types of its own. */
bool gflux_host_ex_handler(int type, struct pt_regs *regs, int trapnr,
			   unsigned long error_code, unsigned long fault_addr)
{
	return false;
}

#ifdef CONFIG_RING2
/*
 * Host calls from the guest at CPL2 enter the host SYSCALL path through a CPL3
 * page: the switcher returns there with SYSRET and the trampoline re-enters it
 * with the result in %r10. The page and its stack are ordinary host mappings;
 * the CPL3 trampoline is the only user context the host sees.
 */
void gflux_ring2_tramp_init(void)
{
	static const unsigned char code[] = {
		0x49, 0x89, 0xc2,			/* mov %rax, %r10 */
		0xb8, 0x01, 0x00, 0x66, 0x67,		/* mov $GFLUX_HYPERCALL_KERNEL_RET, %eax */
		0x0f, 0x05,				/* syscall */
		0x0f, 0x0b,				/* ud2 */
	};
	struct gflux_ring2_trampoline tramp;
	unsigned long page, stack;

	page = host_mmap(0, PAGE_SIZE, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	stack = host_mmap(0, 4 * PAGE_SIZE, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (IS_ERR_VALUE(page) || IS_ERR_VALUE(stack))
		panic("gflux: cannot map the ring2 host call trampoline\n");
	memcpy((void *)page, code, sizeof(code));
	if (host_mprotect(page, PAGE_SIZE, PROT_READ | PROT_EXEC))
		panic("gflux: cannot protect the ring2 host call trampoline\n");
	tramp.code = page;
	tramp.stack = stack + 4 * PAGE_SIZE;
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_RING2_TRAMPOLINE,
				   (unsigned long)&tramp))
		panic("gflux: cannot register the ring2 host call trampoline\n");
}
#endif
