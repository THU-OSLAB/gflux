// SPDX-License-Identifier: GPL-2.0
/* Task-owned Shared tails; complete exception records stay on Flux stacks. */
#include <linux/mm.h>
#include <linux/init.h>
#include <linux/idr.h>
#include <linux/bitmap.h>
#include <linux/kernel_stat.h>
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
#include <uapi/asm/gflux_ops.h>
#include <uapi/asm/gflux_context.h>
#include <uapi/asm/gflux_exception.h>
#include <uapi/asm/mpk.h>

struct gflux_return_state {
	struct mm_struct *mm;
	struct page *page;
	unsigned long address;
	/* Protected provenance, never inferred from an App-selected RSP alone. */
	DECLARE_BITMAP(frames, PAGE_SIZE / sizeof(u64));
#ifdef CONFIG_GFLUX_SELFTEST
	bool probe_pending, probe_inflight;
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

#if defined(CONFIG_GFLUX_SELFTEST) && defined(CONFIG_GFLUX_MPK)
#include "../tests/local_return.c"
#else
bool gflux_local_return_probe(struct gflux_context *context)
{
	return false;
}
void gflux_local_return_probe_notify(void) { }
#endif

static bool local_return_frame_base(unsigned long ip, unsigned long sp,
				    unsigned long *base)
{
	/* MPK-off has no protected shared return page. The exact local IRET PC
	 * and the current task stack bound still identify a failed return tail;
	 * this is classification for signal delivery, not an isolation check.
	 */
#ifndef CONFIG_GFLUX_MPK
	unsigned long bottom = (unsigned long)task_stack_page(current);
	unsigned long top = task_stack_top(current);

	if (ip != (unsigned long)__gflux_iret_instruction || (sp & 7) ||
	    sp < bottom + 15 * sizeof(u64) || sp > top - 5 * sizeof(u64))
		return false;
	*base = sp - 15 * sizeof(u64);
	return true;
#else
	struct gflux_return_state *state = current->thread.return_state;
	unsigned long consumed = 0, offset;

	if (!state || state->mm != current->mm ||
	    ip < (unsigned long)__gflux_iret_app_gate + 3 ||
	    ip > (unsigned long)__gflux_iret_instruction ||
	    sp < state->address || sp >= state->address + PAGE_SIZE || (sp & 7))
		return false;
	if (ip >= (unsigned long)__gflux_iret_pop) {
		offset = ip - (unsigned long)__gflux_iret_pop;
		if (offset < 16) {
			if (offset & 1)
				return false;
			consumed = offset * 4;
		} else {
			consumed = 64 + (offset - 16) * 8;
		}
	}
	if (sp - state->address < consumed)
		return false;
	*base = sp - consumed;
	return *base - state->address <= PAGE_SIZE - sizeof(struct gflux_return_frame) &&
		test_bit((*base - state->address) / sizeof(u64), state->frames);
#endif
}

bool gflux_local_return_source(unsigned long ip, unsigned long sp)
{
	unsigned long base;

#ifndef CONFIG_GFLUX_MPK
	return local_return_frame_base(ip, sp, &base);
#else
	/* A forged near-bottom RSP is not a nested kernel continuation. Natural
	 * nesting hits the protected task-stack bound well before this tail bound.
	 */
	return local_return_frame_base(ip, sp, &base) &&
		sp - current->thread.return_state->address >= sizeof(struct gflux_return_frame);
#endif
}

bool gflux_local_return_fault(struct gflux_context *context)
{
#ifdef CONFIG_GFLUX_MPK
	struct gflux_return_state *state = current->thread.return_state;
#endif
	const u64 *iret;

	if (context->ip != (unsigned long)__gflux_iret_instruction ||
	    context->pkru != (IS_ENABLED(CONFIG_GFLUX_MPK) ?
			      GFLUX_MPK_APP_PKRU : GFLUX_MPK_KERNEL_PKRU) ||
	    (context->vector != GFLUX_TRAP_GP && context->vector != GFLUX_TRAP_SS) ||
	    !gflux_local_return_source(context->ip, context->sp))
		return false;
#ifdef CONFIG_GFLUX_MPK
	if (context->sp - state->address > PAGE_SIZE - 5 * sizeof(u64))
		return false;
	/* IRET has already restored all GPRs, but not the five architectural
	 * return words. Attribute rejection to the attempted App continuation,
	 * as Linux does for a bad user IRET, not to this trusted instruction.
	 */
	iret = page_address(state->page) + context->sp - state->address;
#else
	iret = (const u64 *)context->sp;
#endif
	context->ip = iret[0];
	context->flags = iret[2];
	context->sp = iret[3];
	context->address = 0;
	return true;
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

static struct gflux_return_frame *shared_return_frame(const struct pt_regs *regs,
						     unsigned long *alias)
{
	struct gflux_return_state *state = current->thread.return_state;
	unsigned long top, base;

	BUG_ON(!state || state->mm != current->mm);
	top = state->address + PAGE_SIZE;
	/* A nested return tail grows below the interrupted RSP. Consumed words
	 * may be reused; unconsumed outer registers and IRET words stay intact.
	 */
	if (gflux_local_return_source(regs->ip, regs->sp)) {
		top = regs->sp;
		BUG_ON(!local_return_frame_base(regs->ip, regs->sp, &base));
		/* Returning to an outer tail retires all deeper frames, but never
		 * its own unread words. Preserve the outer provenance as well.
		 */
		bitmap_clear(state->frames, 0, (base - state->address) / sizeof(u64));
	} else {
		bitmap_zero(state->frames, PAGE_SIZE / sizeof(u64));
	}
	BUG_ON(top - state->address < sizeof(struct gflux_return_frame));
	*alias = top - sizeof(struct gflux_return_frame);
	__set_bit((*alias - state->address) / sizeof(u64), state->frames);
	return page_address(state->page) + (*alias - state->address);
}

void __noreturn gflux_return_regs(const struct pt_regs *regs,
		unsigned long fsbase, unsigned int pkru, bool enable_irqs)
{
	struct gflux_return_frame local, *frame = &local;
	unsigned long alias = (unsigned long)&local;
	bool probe = false;

	BUILD_BUG_ON(sizeof(local) != 160);
	BUG_ON(pkru != GFLUX_MPK_KERNEL_PKRU && pkru != GFLUX_MPK_APP_PKRU);
	local_irq_disable();
#ifdef CONFIG_GFLUX_MPK
	if (pkru == GFLUX_MPK_APP_PKRU)
		frame = shared_return_frame(regs, &alias);
#ifdef CONFIG_GFLUX_SELFTEST
	probe = local_return_probe_arm(pkru);
#endif
#endif
#define COPY_GPR(name, field) frame->gprs[GFLUX_GPR_##name] = regs->field
	COPY_GPR(R15, r15); COPY_GPR(R14, r14); COPY_GPR(R13, r13); COPY_GPR(R12, r12);
	COPY_GPR(R11, r11); COPY_GPR(R10, r10); COPY_GPR(R9, r9); COPY_GPR(R8, r8);
	COPY_GPR(RDI, di); COPY_GPR(RSI, si); COPY_GPR(RBP, bp); COPY_GPR(RBX, bx);
	COPY_GPR(RDX, dx); COPY_GPR(RCX, cx); COPY_GPR(RAX, ax);
#undef COPY_GPR
	frame->ip = regs->ip;
	frame->cs = 0x23;
	frame->flags = (regs->flags & GFLUX_RETURN_RFLAGS_MASK) | 0x202;
	frame->sp = regs->sp;
	frame->ss = 0x1b;
	/* Until the assembly stack switch, an interrupt sees a protected C
	 * frame and kernel PKRU. Shared-tail nesting starts only after that.
	 */
	if (enable_irqs)
		local_irq_enable();
	gflux_iret_local(alias, pkru, fsbase, probe);
}
