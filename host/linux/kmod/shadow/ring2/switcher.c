// SPDX-License-Identifier: GPL-2.0
/*
 * Ring2 switcher: the guest kernel runs at CPL2 on the same page-table root as
 * its application, so the direct switches write no CR3 and return to the guest
 * with IRETQ to CPL2.
 *
 * Each guest root starts with an empty lower half. Application mappings
 * come from the normal shadow publisher. The guest kernel's supervisor
 * mappings are populated from the host mm on first touch.
 */
#include <linux/context_tracking.h>
#include <linux/mm.h>
#include <asm/fpu/api.h>
#include <asm/desc.h>
#include <asm/pgtable.h>
#include <asm/trap_pf.h>
#include <asm/trapnr.h>
#include <gflux/linux/layout.h>

#include "entry/cpu_regs.h"
#include "mm.h"
#include "switcher.h"
#include "symbols.h"
#include "pks.h"

static void (*restore_fpu)(void) __ro_after_init;

int __init gflux_ring2_init(void)
{
	/* Newer host kernels restrict the direct export to KVM. */
	restore_fpu = (void *)gflux_lookup_symbol("switch_fpu_return");
	if (!restore_fpu)
		return -ENOENT;
	if (IS_ENABLED(CONFIG_GFLUX_PKS))
		return gflux_pks_init_tss();
	return 0;
}

/* The selectors use the padding after Linux's 16 descriptors. */
enum {
	GDT_ENTRY_RING2_CS = GFLUX_RING2_CS >> 3,
	GDT_ENTRY_RING2_DS = GFLUX_RING2_DS >> 3,
};
static_assert(GDT_ENTRY_RING2_CS >= GDT_ENTRIES);
static_assert((GDT_ENTRY_RING2_DS + 1) * sizeof(struct desc_struct) <= sizeof(struct gdt_page));

/* The entry aliases differ from Linux even with PKS. Install both CR4
 * changes in one write, keeping the original PGE across vCPU handoffs.
 * The hotplug callback requires PKS to be unused on every host CPU.
 */
static const unsigned long cr4_pks = IS_ENABLED(CONFIG_GFLUX_PKS) ? GFLUX_CR4_PKS : 0;

void gflux_ring2_restore_cr4(struct gflux_switcher_cpu *sw)
{
	if (sw->restore_pge || cr4_pks) {
		gflux_cr4_update_irqsoff(sw->restore_pge ? X86_CR4_PGE : 0, cr4_pks);
		sw->restore_pge = false;
	}
}

void gflux_ring2_load(struct gflux_switcher_cpu *sw)
{
	struct desc_ptr gdtr;
	struct desc_struct *gdt = get_current_gdt_rw();
	struct desc_struct cs = GDT_ENTRY_INIT(DESC_CODE64 | _DESC_DPL(2), 0, 0xfffff);
	struct desc_struct ds = GDT_ENTRY_INIT(DESC_DATA64 | _DESC_DPL(2), 0, 0xfffff);

	if (gflux_cr4_read_shadow() & X86_CR4_PGE)
		sw->restore_pge = true;
	gflux_cr4_update_irqsoff(cr4_pks, X86_CR4_PGE);

	/* Keep the host's read-only alias, extending its limit only while
	 * a vCPU is loaded. The scheduler restores host_gdt on switch-out.
	 */
	native_store_gdt(&sw->host_gdt);
	gdtr = sw->host_gdt;
	write_gdt_entry(gdt, GDT_ENTRY_RING2_CS, &cs, 0);
	write_gdt_entry(gdt, GDT_ENTRY_RING2_DS, &ds, 0);
	gdtr.size = (GDT_ENTRY_RING2_DS + 1) * sizeof(*gdt) - 1;
	native_load_gdt(&gdtr);
}

/* Supervisor links are published once and outlive every fault in
 * this aspace. Only a missing link requires root_lock.
 */
static bool guest_linked(pgd_t *root, unsigned long va)
{
	pgd_t *top = pgd_offset_pgd(root, va);

	return !pgd_none(smp_load_acquire(top)) &&
	       p4d_present(READ_ONCE(*p4d_offset(top, va)));
}

/* The guest root owns the leaf. A private root only needs a directory
 * link, so application switches never duplicate supervisor mappings.
 */
static int guest_install(struct gflux_vcpu *vcpu, struct gflux_aspace *aspace,
			 unsigned long va, pte_t pte, u64 seq)
{
	struct gflux_mm_ctx *ctx = vcpu->ctx;
	struct gflux_aspace *guest = ctx->guest;
	pte_t *leaf = gflux_shadow_guest_pte(guest, va);
	int ret = 0;

	if (!leaf)
		return -ENOMEM;
	spin_lock(&guest->root_lock);
	if (READ_ONCE(ctx->dead)) {
		ret = -ESHUTDOWN;
		goto out;
	}
	if (gflux_invalidate_retry(ctx, seq)) {
		ret = -EAGAIN;
		goto out;
	}
	if (!pte_present(*leaf))
		set_pte(leaf, pte);
out:
	spin_unlock(&guest->root_lock);

	/* A concurrent zap may remove the leaf, never the directory. */
	if (!ret && aspace && !guest_linked(aspace->root, va)) {
		spin_lock(&aspace->root_lock);
		if (!gflux_shadow_share(aspace, guest->root, va, va + PAGE_SIZE,
					&vcpu->binding.reserve))
			ret = -ENOMEM;
		spin_unlock(&aspace->root_lock);
	}
	return ret;
}

static bool guest_fault(struct gflux_vcpu *vcpu, struct gflux_aspace *aspace,
			unsigned long address, unsigned long error)
{
	struct gflux_mm_ctx *ctx = vcpu->ctx;
	unsigned long va = address & PAGE_MASK;
	struct vm_area_struct *vma;
	unsigned long prot;
	struct page *page;
	pte_t pte;
	int ret = -EFAULT;
	u64 seq;

	if (error & X86_PF_PROT)
		return false;
	if (!((va >= GFLUX_VMALLOC_START && va < GFLUX_VMALLOC_END) ||
	      (va >= GFLUX_PHYS_BASE && va < smp_load_acquire(&ctx->ram_end)) ||
	      (va >= GFLUX_IMAGE_BASE && va < GFLUX_IMAGE_END)))
		return false;

	mmap_read_lock(ctx->mm);
	vma = vma_lookup(ctx->mm, va);
	if (!vma || !(vma->vm_flags & VM_READ) ||
	    ((error & X86_PF_WRITE) && !(vma->vm_flags & VM_WRITE)) ||
	    ((error & X86_PF_INSTR) && !(vma->vm_flags & VM_EXEC)))
		goto out;
	prot = pgprot_val(PAGE_KERNEL) & ~(_PAGE_GLOBAL | _PAGE_DIRTY);
	if (!(vma->vm_flags & VM_WRITE))
		prot &= ~_PAGE_RW;
	if (vma->vm_flags & VM_EXEC)
		prot &= ~_PAGE_NX;
	seq = gflux_invalidate_snapshot(ctx);
	if (get_user_pages_remote(ctx->mm, va, 1, (prot & _PAGE_RW) ? FOLL_WRITE : 0,
				  &page, NULL) != 1)
		goto out;

	pte = pfn_pte(page_to_pfn(page), __pgprot(prot));
	if (IS_ENABLED(CONFIG_GFLUX_PKS))
		pte = __pte(pte_val(pte) | GFLUX_KEY_GUEST);
	ret = guest_install(vcpu, aspace, va, pte, seq);
	put_page(page);
out:
	mmap_read_unlock(ctx->mm);
	/* A racing invalidation requires a fresh fault, after dropping GUP. */
	return !ret || ret == -EAGAIN;
}

/* The entry has switched to the host root and task stack with IRQs off.
 * Unload can race only while IRQs are enabled around the blocking GUP.
 */
bool noinstr gflux_ring2_guest_trap_handler(struct gflux_vcpu *vcpu, struct gflux_trap_frame *frame,
				    unsigned long address)
{
	/* The active reference follows the vCPU if GUP sleeps. */
	struct gflux_aspace *aspace = raw_cpu_read(gflux_switcher_cpu.active)->aspace;
	struct gflux_guest_trap *trap = &frame->trap;
	struct gflux_kernel_fault *fault = &vcpu->state->fault;
	unsigned long entry = READ_ONCE(fault->entry);
	bool resume;

	lockdep_hardirqs_off(_RET_IP_);
	user_exit_irqoff();
	instrumentation_begin();
	trace_hardirqs_off_finish();
	reinit_completion(&vcpu->trap_done);
	local_irq_enable();
	resume = trap->vector == X86_TRAP_PF && guest_fault(vcpu, aspace, address, trap->error);
	/* Only the guest exception table knows which instructions can be
	 * fixed up. Keep the application frame intact, including on nested
	 * first touches while the guest reads its exception table.
	 */
	if (!resume && !vcpu->state->in_app && !fault->exit &&
	    entry >= GFLUX_IMAGE_BASE && entry < GFLUX_IMAGE_END) {
		static_assert(sizeof(frame->gprs) == offsetof(struct gflux_user_frame, orig_ax));
		memcpy(&fault->frame, frame->gprs, sizeof(frame->gprs));
		fault->frame.ip = trap->ip;
		fault->frame.sp = trap->sp;
		fault->frame.flags = trap->flags;
		fault->vector = trap->vector;
		fault->error = trap->error;
		fault->address = address;
		fault->exit = GFLUX_EXIT_KERNEL_EXCEPTION;
		trap->ip = entry;
		trap->flags = X86_EFLAGS_FIXED | X86_EFLAGS_IF;
		resume = true;
	}
	if (!resume)
		pr_err_ratelimited("gflux: guest exception vector=%lu error=%#lx ip=%#lx sp=%#lx address=%#lx\n",
				   trap->vector, trap->error, trap->ip, trap->sp, address);
	local_irq_disable();
	complete(&vcpu->trap_done);
	resume = resume && !READ_ONCE(vcpu->binding.released);
	/* GUP may sleep. A direct IRET bypasses Linux's usual return to
	 * userspace, which reloads this thread's deferred vector state.
	 */
	if (resume && test_thread_flag(TIF_NEED_FPU_LOAD))
		restore_fpu();
	trace_hardirqs_on_prepare();
	lockdep_hardirqs_on_prepare();
	instrumentation_end();
	user_enter_irqoff();
	lockdep_hardirqs_on(_RET_IP_);
	return resume;
}
