// SPDX-License-Identifier: GPL-2.0
/* Task-owned shared restore operands; per-CPU committed return descriptors. */
#include <linux/mm.h>
#include <linux/init.h>
#include <linux/idr.h>
#include <asm/runtime.h>
#include <asm/r0_call.h>
#include <asm/x86/current.h>
#include <linux/kernel_stat.h>
#include <linux/percpu.h>
#include <linux/rcupdate.h>
#include <linux/sched/mm.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <asm/aspace.h>
#include <asm/local_return.h>
#include <asm/ptpool.h>
#include <asm/ptrace.h>
#include <asm/notify.h>
#include <asm/irq.h>
#include <uapi/gflux/ops.h>
#include <uapi/gflux/context.h>
#include <uapi/gflux/exception.h>
#include <uapi/gflux/mpk.h>

struct gflux_return_state {
	struct mm_struct *mm;
	struct page *page;
	unsigned long address;
#ifdef CONFIG_GFLUX_SELFTEST
	bool probe_pending;
#endif
	struct work_struct free_work;
};

/* A task tail pins its mm (and R0 root capability) past the last mmput.
 * Keep its deferred destruction in a flushable, reclaim-safe domain, rather
 * than making an address-space allocation wait for unrelated system work.
 */
static struct workqueue_struct *return_free_wq;

static int __init return_work_init(void)
{
	return_free_wq = alloc_workqueue("gflux-return-free", WQ_MEM_RECLAIM, 0);
	return return_free_wq ? 0 : -ENOMEM;
}
core_initcall(return_work_init);

void gflux_return_reclaim(void)
{
	/* Called only from new-mm admission, with no return_mutex held. Task
	 * destruction first runs from call_rcu, then enqueues return_free_work.
	 * A grace period alone does not finish either stage. Work queued after
	 * this barrier/flush snapshot may remain; admission retries only once.
	 */
	might_sleep();
	if (!return_free_wq)
		return;
	rcu_barrier();
	flush_workqueue(return_free_wq);
}

/* These private directories are outside the Linux VMA tree. Allocation and
 * publication are serialized by return_mutex, never by an App-owned value.
 * Partial allocation remains owned by the mm and is reclaimed at pgd_free.
 */
static unsigned long *return_pte(struct mm_struct *mm, unsigned long address,
				 bool allocate)
{
	unsigned long *table = (void *)mm->pgd, *entry;
	unsigned int level;

	lockdep_assert_held(&mm->context.return_mutex);
	for (level = 4; level > 1; level--) {
		entry = table + ((address >> (PAGE_SHIFT + 9 * (level - 1))) & 511);
		if (!READ_ONCE(*entry)) {
			void *child;

			if (!allocate)
				return NULL;
			child = gflux_pt_alloc_reclaim(mm, level - 1);
			if (!child)
				return NULL;
			gflux_pt_link(entry, __pa(child) | _PAGE_TABLE, level);
		}
		BUG_ON((*entry & ~GFLUX_PFN_MASK) != _PAGE_TABLE &&
		       (*entry & ~GFLUX_PFN_MASK) != (_PAGE_TABLE | _PAGE_ACCESSED));
		table = __va(*entry & GFLUX_PFN_MASK);
	}
	return table + ((address >> PAGE_SHIFT) & 511);
}

int gflux_return_alloc(struct task_struct *task)
{
	struct mm_struct *mm = task->mm;
	struct gflux_return_state *state;
	unsigned long *pte;
	int slot, error = -ENOMEM;

	if (!mm)
		return 0;
	error = gflux_runtime_prepare(mm);
	if (error)
		return error;
	error = -ENOMEM;
	if (!return_free_wq)
		return -ENOMEM;
	BUG_ON(task->thread.return_state);
	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	state->page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!state->page)
		goto free_state;
	mutex_lock(&mm->context.return_mutex);
	slot = ida_alloc_range(mm->context.return_slots, 0,
		(GFLUX_RETURN_END - GFLUX_RETURN_BASE) / PAGE_SIZE - 1, GFP_KERNEL);
	if (slot < 0) {
		error = slot;
		goto unlock;
	}
	state->address = GFLUX_RETURN_BASE + (unsigned long)slot * PAGE_SIZE;
	pte = return_pte(mm, state->address, true);
	if (!pte) {
		ida_free(mm->context.return_slots, slot);
		goto unlock;
	}
	BUG_ON(*pte || gflux_pt_frame(page_to_phys(state->page)));
	/* Hardware read-only even for Flux through this alias. Flux writes only
	 * via its protected direct map; App never supplies a PFN or PTE here.
	 */
	gflux_pt_check_mapping(mm, state->address, pte, 1);
	WRITE_ONCE(*pte, page_to_phys(state->page) | _PAGE_PRESENT | _PAGE_USER |
		   _PAGE_NX | _PAGE_SHARED_KEY);
	state->mm = mm;
#ifdef CONFIG_GFLUX_SELFTEST
	state->probe_pending = true;
#endif
	mmgrab(mm);
	task->thread.return_state = state;
	mutex_unlock(&mm->context.return_mutex);
	return 0;
unlock:
	mutex_unlock(&mm->context.return_mutex);
	__free_page(state->page);
free_state:
	kfree(state);
	return error;
}

static void return_free_work(struct work_struct *work)
{
	struct gflux_return_state *state = container_of(work, struct gflux_return_state, free_work);
	struct mm_struct *mm = state->mm;
	unsigned long *pte;

	mutex_lock(&mm->context.return_mutex);
	pte = return_pte(mm, state->address, false);
	BUG_ON(!pte || (*pte & GFLUX_PFN_MASK) != page_to_phys(state->page));
	gflux_pt_exchange(pte, 0);
	BUG_ON(gflux_aspace_invalidate(mm, state->address, state->address + PAGE_SIZE));
	ida_free(mm->context.return_slots, (state->address - GFLUX_RETURN_BASE) / PAGE_SIZE);
	mutex_unlock(&mm->context.return_mutex);
	__free_page(state->page);
	kfree(state);
	mmdrop(mm);
}

void gflux_return_release(struct task_struct *task)
{
	struct gflux_return_state *state = task->thread.return_state;

	task->thread.return_state = NULL;
	if (state) {
		/* arch_release_task_struct may run from an RCU softirq. */
		INIT_WORK(&state->free_work, return_free_work);
		queue_work(return_free_wq, &state->free_work);
	}
}

static void free_return_directory(unsigned long *table, unsigned int level)
{
	unsigned int i;

	for (i = 0; i < PTRS_PER_PTE; i++) {
		unsigned long entry = READ_ONCE(table[i]);

		if (!entry)
			continue;
		BUG_ON(level == 1 || (entry & _PAGE_PSE));
		free_return_directory(__va(entry & GFLUX_PFN_MASK), level - 1);
		gflux_pt_link(table + i, 0, level);
		gflux_pt_free(__va(entry & GFLUX_PFN_MASK));
	}
}

void gflux_return_free_tables(struct mm_struct *mm)
{
	unsigned long address, *root = (void *)mm->pgd;

	/* Called only after R0 has destroyed the root capability. Each live
	 * task tail holds mm_count, so all leaves and their fences are gone.
	 */
	for (address = GFLUX_RETURN_BASE; address < GFLUX_RETURN_END; address += PGDIR_SIZE) {
		unsigned long *slot = root + pgd_index(address), entry = *slot;

		if (!entry)
			continue;
		free_return_directory(__va(entry & GFLUX_PFN_MASK), 3);
		gflux_pt_link(slot, 0, 4);
		gflux_pt_free(__va(entry & GFLUX_PFN_MASK));
	}
}

/*
 * Only the final, non-scheduling return sequence owns this CPU slot. A new
 * task invalidates it at switch time. R0 also checks the current task/root and
 * never upgrades an App-domain interruption to a kernel-domain continuation.
 */
DEFINE_PER_CPU_ALIGNED(struct gflux_return_context, gflux_return_record);

void gflux_register_return(void)
{
	struct gflux_return_registration config = {
		.record = (unsigned long)this_cpu_ptr(&gflux_return_record),
		.current_task = (unsigned long)&this_cpu_ptr(&tls_pcpu)->current_task,
		.start = (unsigned long)__gflux_return_committed,
		.end = (unsigned long)__gflux_return_end,
	};

	BUG_ON(gflux_r0_syscall1(GFLUX_R0_SYSCALL_RETURN_REGISTER, (unsigned long)&config));
}

void gflux_return_invalidate(void)
{
	this_cpu_write(gflux_return_record.root, 0);
}

void __noreturn gflux_return_regs(const struct pt_regs *regs,
		unsigned long fsbase, unsigned int pkru, bool enable_irqs)
{
	struct gflux_return_context *record;
	unsigned long alias, variant;
#ifdef CONFIG_GFLUX_MPK
	struct gflux_return_state *state = current->thread.return_state;
#endif

	local_irq_disable();
	record = this_cpu_ptr(&gflux_return_record);
	BUG_ON(pkru != GFLUX_MPK_KERNEL_PKRU && pkru != GFLUX_MPK_APP_PKRU);
#define COPY_GPR(name, field) record->gprs[GFLUX_GPR_##name] = regs->field
	COPY_GPR(R15, r15); COPY_GPR(R14, r14); COPY_GPR(R13, r13); COPY_GPR(R12, r12);
	COPY_GPR(R11, r11); COPY_GPR(R10, r10); COPY_GPR(R9, r9); COPY_GPR(R8, r8);
	COPY_GPR(RDI, di); COPY_GPR(RSI, si); COPY_GPR(RBP, bp); COPY_GPR(RBX, bx);
	COPY_GPR(RDX, dx); COPY_GPR(RCX, cx); COPY_GPR(RAX, ax);
#undef COPY_GPR
	record->ip = regs->ip;
	record->flags = (regs->flags & GFLUX_RETURN_RFLAGS_MASK) | 0x202;
	record->sp = regs->sp;
	record->fsbase = fsbase;
	record->pkru = pkru;
	record->enabled = enable_irqs;
	record->task = (unsigned long)current;
	record->root = gflux_aspace_root();
	barrier();

	/* POPF cannot reproduce RF, and setting TF here would single-step the
	 * return trampoline. Keep exact debug/invalid-target semantics in R0.
	 */
	if ((record->flags & (X86_EFLAGS_TF | X86_EFLAGS_RF)) ||
		((long)(record->ip << 16) >> 16) != (long)record->ip ||
		((long)(record->sp << 16) >> 16) != (long)record->sp) {
		long error = gflux_r0_syscall1(GFLUX_R0_SYSCALL_CONTEXT_RESUME, 0);
		panic("gflux context resume returned: %ld", error);
	}

	alias = (unsigned long)record;
	variant = 0;
#ifdef CONFIG_GFLUX_MPK
	if (pkru == GFLUX_MPK_APP_PKRU) {
		unsigned int cpu = raw_smp_processor_id();

		variant = cpu * GFLUX_RETURN_VARIANTS;
		BUG_ON(!state || state->mm != current->mm);
		/* App can read but never alter these operands. No App stack write,
		 * no red-zone scratch, and no live R3 return-tail nesting.
		 */
		memcpy(page_address(state->page), record, 17 * sizeof(u64));
		alias = state->address;
		gflux_runtime_return_target(cpu, record->ip);
#ifdef CONFIG_GFLUX_SELFTEST
		if (state->probe_pending) {
			static atomic_t next_probe = ATOMIC_INIT(0);
			state->probe_pending = false;
			variant += 1 + (unsigned int)atomic_inc_return(&next_probe) % 5;
		}
#endif
	}
#endif
	gflux_return_local(alias, pkru, fsbase,
		enable_irqs ? gflux_current_notify() : NULL, variant);
}
