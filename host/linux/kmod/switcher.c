// SPDX-License-Identifier: GPL-2.0
/*
 * Host side of the switcher: per-CPU loading of a host thread's switcher
 * state, guest events, and the lifetime of a host thread's switcher state.
 *
 * A registered host thread keeps the switcher's SYSCALL entry loaded
 * while it is scheduled; a preempt notifier restores the host entry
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
#include <linux/smp.h>
#include <linux/static_call.h>

#include <asm/cpu_entry_area.h>
#include <asm/desc.h>
#include <asm/msr.h>
#include <asm/pgtable.h>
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
static_assert(offsetof(struct gflux_thread_state, frame.gsbase) == ST_FRAME_TOP);
static_assert(offsetof(struct gflux_thread_state, frame.gsbase) == ST_GSBASE);
static_assert(offsetof(struct gflux_thread_state, exit) == ST_EXIT);
static_assert(offsetof(struct gflux_thread_state, vector) == ST_VECTOR);
static_assert(offsetof(struct gflux_thread_state, error_code) == ST_ERROR);
static_assert(offsetof(struct gflux_thread_state, address) == ST_ADDRESS);
static_assert(offsetof(struct gflux_thread_state, pending) == ST_PENDING);
static_assert(offsetof(struct gflux_thread_state, kernel_entry) == ST_KERNEL_ENTRY);
static_assert(offsetof(struct gflux_thread_state, kernel_sp) == ST_KERNEL_SP);
static_assert(offsetof(struct gflux_thread_state, kernel_gsbase) == ST_KERNEL_GSBASE);
static_assert(offsetof(struct gflux_thread_state, publish.count) == ST_PUBLISH_COUNT);
static_assert(sizeof(struct gflux_thread_state) <= PAGE_SIZE);
static_assert(GFLUX_EXIT_SYSCALL == SW_EXIT_SYSCALL);
static_assert(GFLUX_EXIT_EXCEPTION == SW_EXIT_EXCEPTION);
static_assert(GFLUX_EXIT_EVENT == SW_EXIT_EVENT);

DEFINE_PER_CPU_ALIGNED(struct gflux_switcher_cpu, gflux_switcher_cpu);
/* Host SYSCALL entry, the same on every CPU. */
unsigned long gflux_host_lstar;
/* CR3_NOFLUSH when the CPU uses PCIDs, else 0. */
unsigned long gflux_switcher_noflush;
/* 64 minus the number of significant virtual address bits. */
u8 gflux_switcher_va_shift;

static void gflux_host_syscall_default(void);
/* Patched at init to the host SYSCALL entry: a direct jump, never a RET. */
DEFINE_STATIC_CALL(gflux_host_syscall, gflux_host_syscall_default);

/* Frees host threads; destroyed at module exit after the last one. */
static struct workqueue_struct *gflux_switcher_wq;
/* The IDT page an application page table maps at the CPU entry area. */
static gate_desc gflux_switcher_idt[256] __aligned(PAGE_SIZE);
/* PGD entry of the cloned CPU entry area path, for application roots. */
static unsigned long gflux_switcher_idt_entry;
static unsigned long *gflux_idt_tables[4];
static unsigned int gflux_idt_tables_nr;
static bool gflux_idt_global_was_set;
static bool gflux_switcher_idt_installed;

extern const char gflux_switcher_stubs[];
extern const char gflux_switcher_syscall[];

static void gflux_host_syscall_default(void)
{
	BUG();
}

static void gate_set_offset(gate_desc *gate, unsigned long address)
{
	gate->offset_low = (u16)address;
	gate->offset_middle = (u16)(address >> 16);
	gate->offset_high = (u32)(address >> 32);
}

/*
 * Helpers for the cloned CPU entry area path. One cloned path replaces the
 * read-only IDT PTE with the switcher's page; every application root points its
 * CPU entry area PGD slot at this path. Sibling entries keep pointing at the
 * host's shared lower tables, like pgd_alloc() does for the kernel half.
 */
static int gflux_idt_clone_table(unsigned long *slot, unsigned long **table)
{
	unsigned long entry = *slot;
	unsigned long *copy;

	if (!(entry & _PAGE_PRESENT) || (entry & _PAGE_PSE))
		return -EINVAL;
	copy = (void *)__get_free_page(GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, __va(__sme_clr(entry & PTE_PFN_MASK)), PAGE_SIZE);
	gflux_idt_tables[gflux_idt_tables_nr++] = copy;
	*slot = __sme_pa(copy) | (entry & PTE_FLAGS_MASK);
	*table = copy;
	return 0;
}

static void gflux_idt_free_tables(void)
{
	while (gflux_idt_tables_nr)
		free_page((unsigned long)gflux_idt_tables[--gflux_idt_tables_nr]);
}

static void gflux_flush_tlb_all_ipi(void *unused)
{
	__flush_tlb_all();
}

/*
 * Clear or restore _PAGE_GLOBAL on the host's read-only IDT mapping. A global
 * translation would otherwise be shared by every PCID and hide the
 * per-application IDT.
 */
static bool gflux_host_idt_global(bool set)
{
	unsigned long va = CPU_ENTRY_AREA_RO_IDT;
	pgd_t *pgdp = pgd_offset_pgd(gflux_kernel_pgd, va);
	p4d_t *p4dp;
	pud_t *pudp;
	pmd_t *pmdp;
	pte_t *ptep;
	unsigned long old, v;

	if (pgd_none(*pgdp))
		return false;
	p4dp = p4d_offset(pgdp, va);
	if (p4d_none(*p4dp))
		return false;
	pudp = pud_offset(p4dp, va);
	if (pud_none(*pudp))
		return false;
	pmdp = pmd_offset(pudp, va);
	if (pmd_none(*pmdp) || pmd_leaf(*pmdp))
		return false;
	ptep = pte_offset_kernel(pmdp, va);
	old = pte_val(*ptep);
	v = set ? (old | _PAGE_GLOBAL) : (old & ~_PAGE_GLOBAL);
	if (v != old) {
		set_pte(ptep, __pte(v));
		on_each_cpu(gflux_flush_tlb_all_ipi, NULL, 1);
	}
	return old & _PAGE_GLOBAL;
}

/* The PTE page of the cloned path, with the switcher's IDT page in it. */
static int gflux_clone_idt_path(void)
{
	unsigned long va = CPU_ENTRY_AREA_RO_IDT;
	unsigned long *table, *leaf;
	int err;

	gflux_switcher_idt_entry = pgd_val(*pgd_offset_pgd(gflux_kernel_pgd, va));
	err = gflux_idt_clone_table(&gflux_switcher_idt_entry, &table);
	if (!err && pgtable_l5_enabled())
		err = gflux_idt_clone_table(&table[p4d_index(va)], &table);
	if (!err)
		err = gflux_idt_clone_table(&table[pud_index(va)], &table);
	if (!err)
		err = gflux_idt_clone_table(&table[pmd_index(va)], &table);
	if (err)
		return err;
	leaf = &table[pte_index(va)];
	if (!(*leaf & _PAGE_PRESENT))
		return -EINVAL;
	*leaf = __sme_set(slow_virt_to_phys(gflux_switcher_idt)) |
		(*leaf & PTE_FLAGS_MASK & ~_PAGE_GLOBAL);
	return 0;
}

static bool gflux_host_gate_kept(int vector)
{
	return vector == X86_TRAP_NMI || vector == X86_TRAP_DB ||
	       vector == X86_TRAP_MC || vector == X86_TRAP_DF;
}

/*
 * Copy the host IDT and point every vector that can be raised under an
 * application root at its stub; each stub's patched direct jump enters the
 * host gate for ring 0 events and host IRQs. NMI, #DB, #MC and #DF keep their host gates.
 */
static int gflux_build_idt(struct desc_ptr *host_desc)
{
	const gate_desc *host = (const gate_desc *)host_desc->address;
	unsigned long addr;
	int i;

	/* Every patched host gate jump is a five-byte near jump. */
	for (i = 0; i < 256; i++) {
		long displacement = gate_offset(&host[i]) -
			((unsigned long)gflux_switcher_stubs + i * SW_STUB_SIZE + SW_IRQ_TRAMP + 5);

		if (!gflux_host_gate_kept(i) && host[i].bits.p &&
		    displacement != (s32)displacement)
			return -ERANGE;
	}
	memcpy(gflux_switcher_idt, host, sizeof(gflux_switcher_idt));
	cpus_read_lock();
	for (i = 0; i < 256; i++) {
		if (gflux_host_gate_kept(i))
			continue;
		addr = (unsigned long)gflux_switcher_stubs + i * SW_STUB_SIZE;
		if (host[i].bits.p)
			arch_static_call_transform((void *)(addr + SW_IRQ_TRAMP), NULL,
						   (void *)gate_offset(&host[i]), true);
		gate_set_offset(&gflux_switcher_idt[i], addr);
		if (i != X86_TRAP_BP && i != X86_TRAP_OF)
			gflux_switcher_idt[i].bits.dpl = 0;
	}
	cpus_read_unlock();
	return 0;
}

/*
 * The switcher shares the host GDT and TSS, and needs no other host change:
 * with KPTI off the application page table maps the same kernel half, and
 * with IA32 emulation off a compat SYSCALL cannot reach a host system call.
 * The IDT is not loaded: the application roots map it at the CPU entry area
 * address, so the host keeps its own IDT.
 */
int gflux_switcher_init(void)
{
	/* The compat SYSCALL target Linux installs when IA32 emulation is off. */
	unsigned long ignore_sysret = gflux_lookup_symbol("entry_SYSCALL32_ignore") ?:
				      gflux_lookup_symbol("ignore_sysret");
	unsigned long cstar, sysenter_cs, entry_syscall;
	struct desc_ptr host_desc;
	int cpu, err;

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

	store_idt(&host_desc);
	/* With FRED the host delivers events without the IDT and LSTAR. */
#ifdef X86_FEATURE_FRED
	if (cpu_feature_enabled(X86_FEATURE_FRED))
		return -EOPNOTSUPP;
#endif
	if (!host_desc.address || host_desc.size != sizeof(gflux_switcher_idt) - 1) {
		pr_err("switcher requires an IDT-based host kernel (boot with fred=off)\n");
		return -EOPNOTSUPP;
	}
	rdmsrl(MSR_LSTAR, gflux_host_lstar);
	if (!gflux_host_lstar)
		return -EOPNOTSUPP;
	/*
	 * The static call is a direct jump from the switcher entry; the host
	 * entry it reaches then runs its own user-entry mitigations.
	 */
	entry_syscall = gflux_lookup_symbol("entry_SYSCALL_64");
	WARN_ON_ONCE(entry_syscall && entry_syscall != gflux_host_lstar);
	{
		long displacement = gflux_host_lstar -
			((unsigned long)STATIC_CALL_TRAMP_ADDR(gflux_host_syscall) + 5);

		if (displacement != (s32)displacement)
			return -ERANGE;
	}
	static_call_update(gflux_host_syscall, (void *)gflux_host_lstar);
	if (cpu_feature_enabled(X86_FEATURE_PCID))
		gflux_switcher_noflush = X86_CR3_PCID_NOFLUSH;
	gflux_switcher_va_shift = 64 - (__VIRTUAL_MASK_SHIFT + 1);

	/*
	 * The application IDT lives at the host's IDT address, so the host IDTR
	 * is left alone and the mapping only changes under an application CR3.
	 */
	if (host_desc.address != CPU_ENTRY_AREA_RO_IDT) {
		pr_err("switcher: host IDT is not at the CPU entry area\n");
		return -EOPNOTSUPP;
	}
	/* The IDT's PTE page is a snapshot. Intel perf can replace the BTS
	 * and PEBS buffer PTEs after boot. They must stay in shared tables.
	 */
	if (boot_cpu_data.x86_vendor == X86_VENDOR_INTEL &&
	    boot_cpu_has(X86_FEATURE_DS)) {
		for_each_possible_cpu(cpu) {
			unsigned long buffers = (unsigned long)
				&get_cpu_entry_area(cpu)->cpu_debug_buffers;

			if ((buffers & PMD_MASK) == (CPU_ENTRY_AREA_RO_IDT & PMD_MASK)) {
				pr_err("switcher: CPU %d debug buffers share the IDT PTE page\n",
				       cpu);
				return -EOPNOTSUPP;
			}
		}
	}
	err = gflux_build_idt(&host_desc);
	if (err)
		return err;
	err = gflux_clone_idt_path();
	if (err) {
		gflux_idt_free_tables();
		return err;
	}
	gflux_idt_global_was_set = gflux_host_idt_global(false);
	gflux_switcher_idt_installed = true;
	/*
	 * The host IDT is never loaded: the application roots only change the
	 * page table under their own CR3. Check that setup preserved IDTR.
	 */
	{
		struct desc_ptr after;

		store_idt(&after);
		if (WARN_ON_ONCE(after.address != host_desc.address ||
				 after.size != host_desc.size)) {
			gflux_host_idt_global(gflux_idt_global_was_set);
			gflux_idt_free_tables();
			return -EIO;
		}
		pr_info("switcher: application IDT selected by CR3\n");
	}

	for_each_possible_cpu(cpu)
		per_cpu(gflux_switcher_cpu, cpu).self = per_cpu_ptr(&gflux_switcher_cpu, cpu);
	gflux_switcher_wq = alloc_workqueue("gflux_switcher", 0, 0);
	if (!gflux_switcher_wq) {
		gflux_host_idt_global(gflux_idt_global_was_set);
		gflux_switcher_idt_installed = false;
		gflux_idt_free_tables();
		return -ENOMEM;
	}
	preempt_notifier_inc();
	return 0;
}

void gflux_switcher_exit(void)
{
	destroy_workqueue(gflux_switcher_wq);
	preempt_notifier_dec();
	if (gflux_switcher_idt_installed) {
		gflux_host_idt_global(gflux_idt_global_was_set);
		gflux_switcher_idt_installed = false;
	}
	gflux_idt_free_tables();
}

/* Give an application root the cloned CPU entry area path with our IDT. */
void gflux_switcher_aspace_init(pgd_t *root)
{
	root[pgd_index(CPU_ENTRY_AREA_RO_IDT)] =
		native_make_pgd(gflux_switcher_idt_entry);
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
}

static void gflux_switcher_unload(void)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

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
	gflux_shadow_reserve_free(&thread->reserve);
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

/* Raise vector on thread from any context and make its host thread notice. */
void gflux_thread_raise(struct gflux_thread *thread, unsigned int vector)
{
	set_bit(vector, (unsigned long *)&thread->state->pending);
	gflux_thread_kick(thread);
}

static enum hrtimer_restart gflux_thread_timer(struct hrtimer *timer)
{
	struct gflux_thread *thread = container_of(timer, struct gflux_thread, timer);

	gflux_thread_raise(thread, GFLUX_IRQ_VECTOR_TIMER);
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
	gflux_thread_raise(target, vector);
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
