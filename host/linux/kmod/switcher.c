// SPDX-License-Identifier: GPL-2.0
/*
 * The host switcher owns vCPU lifetimes, event delivery and the active
 * entry state on each host CPU.
 *
 * A registered host thread keeps the switcher's SYSCALL entry loaded
 * while it is scheduled; a preempt notifier restores the host entry
 * whenever another task runs. The guest kernel then enters and leaves its
 * application through the switcher without a host system call.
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

#include <asm/invpcid.h>
#include <gflux/linux/abi.h>

#include "ring2/pks.h"
#include "mm.h"
#include "switcher.h"
#include "symbols.h"

#ifdef CONFIG_RING2_PKS
static_assert(offsetof(struct gflux_switcher_cpu, guest_tag) == SW_GUEST_TAG);
static_assert(offsetof(struct gflux_switcher_cpu, shared_root) == SW_SHARED_ROOT);
#endif
static_assert(offsetof(struct gflux_thread_state, publish.switch_root) == ST_SWITCH_ROOT);
static_assert(offsetof(struct gflux_switcher_cpu, active) == SW_ACTIVE);
static_assert(offsetof(struct gflux_switcher_cpu, roots) == SW_ROOTS);
static_assert(sizeof(struct gflux_root) == (1 << SW_ROOT_SHIFT));
static_assert(offsetof(struct gflux_root, cr3) == ROOT_CR3);
static_assert(offsetof(struct gflux_root, key) == ROOT_KEY);
static_assert((SW_ROOT_COUNT & (SW_ROOT_COUNT - 1)) == 0);
#ifdef CONFIG_RING2
static_assert(GFLUX_DEV_IO_PTE_BATCH == SW_PTE_BATCH);
static_assert(GFLUX_DEV_IO_ASPACE_CREATE == SW_ASPACE_CREATE);
static_assert(GFLUX_DEV_IO_ASPACE_DESTROY == SW_ASPACE_DESTROY);
static_assert(GFLUX_DEV_IO_ASPACE_BIND == SW_ASPACE_BIND);
static_assert(GFLUX_DEV_IO_TIMER == SW_TIMER);
static_assert(offsetof(struct gflux_switcher_cpu, va_shift) == SW_VA_SHIFT);
static_assert(offsetof(struct gflux_switcher_cpu, tramp) == SW_TRAMP);
static_assert(offsetof(struct gflux_switcher_cpu, tramp_sp) == SW_TRAMP_SP);
static_assert(offsetof(struct gflux_vcpu, irq) == VCPU_IRQ);
static_assert(offsetof(struct gflux_vcpu, irq.trap.vector) == VCPU_IRQ_VECTOR);
static_assert(sizeof_field(struct gflux_vcpu, irq) == TRAP_WORDS * 8);
static_assert(offsetof(struct gflux_vcpu, host_call.sp) == VCPU_CALL_SP);
static_assert(offsetof(struct gflux_vcpu, host_call.ip) == VCPU_CALL_IP);
static_assert(offsetof(struct gflux_vcpu, host_call.flags) == VCPU_CALL_FLAGS);
static_assert(offsetof(struct gflux_thread_state, in_app) == ST_IN_APP);
#else
static_assert(offsetof(struct gflux_switcher_cpu, in_app) == SW_IN_APP);
#endif
static_assert(offsetof(struct gflux_switcher_cpu, retain) == SW_RETAIN);
static_assert(offsetof(struct gflux_switcher_cpu, state) == SW_STATE);
static_assert(offsetof(struct gflux_switcher_cpu, host_cr3) == SW_HOST_CR3);
static_assert(offsetof(struct gflux_switcher_cpu, scratch) == SW_SCRATCH);
static_assert(offsetof(struct gflux_switcher_cpu, self) == SW_SELF);
static_assert(offsetof(struct gflux_switcher_cpu, iret) == SW_IRET);
static_assert(offsetof(struct gflux_switcher_cpu, vcpu) == SW_VCPU);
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

#ifdef CONFIG_RING2
DEFINE_PER_CPU(struct gflux_switcher_cpu, gflux_switcher_cpu);
/* IST entry cannot assume that SWAPGS has completed. Indexed by CPUNODE. */
unsigned long gflux_ist_cr3[NR_CPUS] __aligned(PAGE_SIZE);
#else
DEFINE_PER_CPU_ALIGNED(struct gflux_switcher_cpu, gflux_switcher_cpu);
#endif
/* Host SYSCALL entry, the same on every CPU. */
unsigned long gflux_host_lstar;
/* CR3_NOFLUSH when the CPU uses PCIDs, else 0. */
static unsigned long gflux_switcher_noflush __ro_after_init;
/* 64 minus the number of significant virtual address bits. */
u8 gflux_switcher_va_shift;

static void gflux_host_syscall_default(void);
/* Patched at init to the host SYSCALL entry: a direct jump, never a RET. */
DEFINE_STATIC_CALL(gflux_host_syscall, gflux_host_syscall_default);

/* Deferred vCPU release. Drained at module exit. */
static struct workqueue_struct *gflux_switcher_wq;
/* The IDT page an application page table maps at the CPU entry area. */
gate_desc gflux_switcher_idt[256] __aligned(PAGE_SIZE);
#ifndef CONFIG_RING2
/* PGD entry of the cloned CPU entry area path, for application roots. */
static unsigned long gflux_switcher_idt_entry;
static unsigned long *gflux_idt_tables[4];
static unsigned int gflux_idt_tables_nr;
static bool gflux_idt_global_was_set;
static bool gflux_switcher_idt_installed;

#endif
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

#ifndef CONFIG_RING2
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

#endif

static bool gflux_host_gate_kept(int vector)
{
	if (IS_ENABLED(CONFIG_RING2))
		return false;
	return vector == X86_TRAP_NMI || vector == X86_TRAP_DB ||
	       vector == X86_TRAP_MC || vector == X86_TRAP_DF;
}

/*
 * Copy the host IDT and point every vector that can be raised under an
 * application root at its stub; each stub's patched direct jump enters the
 * host gate for ring 0 events and host IRQs. Ring2 also redirects IST gates.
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
 * The switcher shares the host GDT and TSS at their CPU entry area VAs.
 * With IA32 emulation off a compat SYSCALL cannot reach a host system call.
 * The IDT is not loaded: the application roots map it at the CPU entry area
 * address, so the host keeps its own IDT.
 */
int __init gflux_switcher_init(void)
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
#if defined(CONFIG_RING2)
	err = gflux_ring2_init();
	if (err)
		return err;
#else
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

#endif
	for_each_possible_cpu(cpu)
		per_cpu(gflux_switcher_cpu, cpu).self = per_cpu_ptr(&gflux_switcher_cpu, cpu);
	gflux_switcher_wq = alloc_workqueue("gflux_switcher", 0, 0);
	if (!gflux_switcher_wq) {
		if (IS_ENABLED(CONFIG_RING2_PKS))
			gflux_pks_exit();
#ifndef CONFIG_RING2
		gflux_host_idt_global(gflux_idt_global_was_set);
		gflux_switcher_idt_installed = false;
		gflux_idt_free_tables();
#endif
		return -ENOMEM;
	}
	preempt_notifier_inc();
	return 0;
}

void gflux_switcher_exit(void)
{
	destroy_workqueue(gflux_switcher_wq);
	preempt_notifier_dec();
	if (IS_ENABLED(CONFIG_RING2_PKS))
		gflux_pks_exit();
#ifndef CONFIG_RING2
	if (gflux_switcher_idt_installed) {
		gflux_host_idt_global(gflux_idt_global_was_set);
		gflux_switcher_idt_installed = false;
	}
	gflux_idt_free_tables();
#endif
}

#ifndef CONFIG_RING2
/* Give an application root the cloned CPU entry area path with our IDT. */
void gflux_switcher_aspace_init(pgd_t *root)
{
	root[pgd_index(CPU_ENTRY_AREA_RO_IDT)] =
		native_make_pgd(gflux_switcher_idt_entry);
}

#endif

/* Linux builds with PTI split the PCID space at bit 11 even with pti=off.
 * Only in this configuration is the upper half unused by the host. The
 * tags belong to the loaded vCPU until it leaves this CPU. A replacement
 * always loads with NOFLUSH clear, even if it reuses the same physical page.
 */
static struct gflux_aspace *gflux_switcher_bind(struct gflux_switcher_cpu *sw,
						struct gflux_aspace *aspace)
{
	struct gflux_root *root = sw->roots;
	struct gflux_aspace *target = aspace ?: sw->guest;
	struct gflux_aspace *old;
	unsigned long pcid = 0;

#ifdef X86_CR3_PTI_PCID_USER_BIT
	if (sw->retain) {
		unsigned int i = sw->next_root;

		sw->next_root = (i + 1) % SW_ROOT_COUNT;
		root = &sw->roots[i];
		pcid = BIT(X86_CR3_PTI_PCID_USER_BIT) | i;
	}
#endif
	old = root->aspace;
	WRITE_ONCE(root->aspace, aspace);
	root->cr3 = target ? __sme_pa(target->root) | pcid : 0;
	/* Pair with destruction before it scans the resident CPU slots. */
	smp_mb();
	root->key = aspace && !READ_ONCE(aspace->destroyed) ? aspace->key : 0;
	sw->active = root;
#ifdef CONFIG_RING2_PKS
	/* Reconsider only on binding changes, outside the syscall hot path. */
	gflux_pks_select_root(sw);
#endif
	return old;
}

static void gflux_drop_roots(struct gflux_switcher_cpu *sw)
{
	unsigned int i;

	/* Keep just the active reference while descheduled. */
	sw->vcpu->aspace = sw->active->aspace;
	for (i = 0; i < SW_ROOT_COUNT; i++) {
		struct gflux_root *root = &sw->roots[i];
		struct gflux_aspace *aspace = root->aspace;

		root->key = 0;
		WRITE_ONCE(root->aspace, NULL);
		if (root != sw->active && aspace)
			gflux_aspace_put(aspace);
	}
	sw->active = NULL;
	sw->next_root = 0;
}

/* Only the host mm is active when the scheduler loads a guest CPU. */
static void gflux_switcher_load(struct gflux_vcpu *vcpu)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

	sw->vcpu = vcpu;
	sw->state = vcpu->state;
	/* Linux has installed this task's mm before sched_in. A migration
	 * or reschedule obtains the new CPU's PCID here, never on RUN.
	 */
	sw->host_cr3 = __read_cr3();
	sw->retain = (sw->host_cr3 & X86_CR3_PCID_MASK) ? gflux_switcher_noflush : 0;
	sw->host_cr3 |= sw->retain;
#ifdef CONFIG_RING2
	gflux_ring2_load(sw);
	sw->va_shift = gflux_switcher_va_shift;
	sw->guest = vcpu->ctx->guest;
#ifdef CONFIG_RING2_PKS
	sw->guest_tag = 0;
#ifdef X86_CR3_PTI_PCID_USER_BIT
	if (sw->retain)
		sw->guest_tag = __sme_pa(sw->guest->root) |
				BIT(X86_CR3_PTI_PCID_USER_BIT) | SW_ROOT_COUNT;
#endif
#endif
	gflux_ist_cr3[smp_processor_id()] = sw->host_cr3 & ~X86_CR3_PCID_NOFLUSH;
	sw->tramp = vcpu->state->host_entry;
	sw->tramp_sp = vcpu->state->host_sp;
#endif
	gflux_switcher_bind(sw, vcpu->aspace);
	wrmsrl(MSR_LSTAR, (unsigned long)gflux_switcher_syscall);
}

#ifdef CONFIG_RING2
static struct preempt_ops gflux_vcpu_preempt_ops;

/* The scheduler has selected next under the runqueue lock. Only the
 * task itself can register or unregister its preempt notifier.
 */
static bool gflux_next_vcpu(struct task_struct *next)
{
	struct preempt_notifier *notifier;

	hlist_for_each_entry(notifier, &next->preempt_notifiers, link)
		if (notifier->ops == &gflux_vcpu_preempt_ops)
			return true;
	return false;
}

#endif

static void gflux_switcher_unload(struct task_struct *next)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

	wrmsrl(MSR_LSTAR, gflux_host_lstar);
#ifdef CONFIG_RING2
	native_load_gdt(&sw->host_gdt);
	/* Carry only the CR4 settings across a direct vCPU switch.
	 * The next vCPU still reloads its GDT, roots and entry state.
	 */
	if (!next || !gflux_next_vcpu(next))
		gflux_ring2_restore_cr4(sw);
	sw->guest = NULL;
#endif
	gflux_drop_roots(sw);
	sw->state = NULL;
	sw->vcpu = NULL;
}

static void gflux_vcpu_free(struct work_struct *work)
{
	struct gflux_vcpu *vcpu = container_of(work, struct gflux_vcpu, free);

	/* irq_work touches its flags after the callback dropped a reference. */
	irq_work_sync(&vcpu->dead);
	put_task_struct(vcpu->task);
	gflux_shadow_reserve_free(&vcpu->reserve);
	unpin_user_page(vcpu->page);
	kfree(vcpu);
	/* Module exit waits for this work item before the text goes away. */
	module_put(THIS_MODULE);
}

static void gflux_vcpu_put(struct gflux_vcpu *vcpu)
{
	if (refcount_dec_and_test(&vcpu->refs))
		queue_work(gflux_switcher_wq, &vcpu->free);
}

/* The scheduler holds its runqueue lock; drop the task's reference later. */
static void gflux_vcpu_dead(struct irq_work *work)
{
	gflux_vcpu_put(container_of(work, struct gflux_vcpu, dead));
}

static void gflux_vcpu_sched_in(struct preempt_notifier *notifier, int cpu)
{
	struct gflux_vcpu *vcpu = container_of(notifier, struct gflux_vcpu, notifier);
	unsigned long flags;

	/* Release IPIs every CPU after setting released; see gflux_vcpu_release(). */
	local_irq_save(flags);
	if (!READ_ONCE(vcpu->released))
		gflux_switcher_load(vcpu);
#ifdef CONFIG_RING2
	else
		/* Release may have raced the previous vCPU's sched_out. */
		gflux_ring2_restore_cr4(this_cpu_ptr(&gflux_switcher_cpu));
#endif
	local_irq_restore(flags);
}

static void gflux_vcpu_sched_out(struct preempt_notifier *notifier,
				   struct task_struct *next)
{
	struct gflux_vcpu *vcpu = container_of(notifier, struct gflux_vcpu, notifier);

	if (this_cpu_read(gflux_switcher_cpu.vcpu) == vcpu)
		gflux_switcher_unload(next);
	if (READ_ONCE(current->__state) == TASK_DEAD)
		irq_work_queue(&vcpu->dead);
}

static struct preempt_ops gflux_vcpu_preempt_ops = {
	.sched_in = gflux_vcpu_sched_in,
	.sched_out = gflux_vcpu_sched_out,
};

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

int gflux_vcpu_register(struct gflux_mm_ctx *ctx, unsigned long state)
{
	struct gflux_vcpu *vcpu;
	struct page *page;
	int err;

	if (!PAGE_ALIGNED(state))
		return -EINVAL;
	/* A task registers once, in one context: the loaded state would be its own. */
	if (raw_cpu_read(gflux_switcher_cpu.vcpu))
		return -EBUSY;
	if (pin_user_pages_fast(state, 1, FOLL_WRITE | FOLL_LONGTERM, &page) != 1)
		return -EFAULT;
	/* The guest must honour a request to return via RUN on a separate
	 * supervisor root. Consume its registration handshake once.
	 */
#ifdef CONFIG_RING2
	{
		struct gflux_thread_state *shared = page_address(page);

		if (IS_ENABLED(CONFIG_RING2_PKS) && !READ_ONCE(shared->publish.switch_root)) {
			unpin_user_page(page);
			return -EPROTO;
		}
		shared->publish.switch_root = 0;
	}
#endif
	vcpu = kzalloc(sizeof(*vcpu), GFP_KERNEL);
	if (!vcpu) {
		unpin_user_page(page);
		return -ENOMEM;
	}
	/* The preempt notifier outlives the context while the task lives. */
	__module_get(THIS_MODULE);
	/* One reference for the context, one for the host task. */
	refcount_set(&vcpu->refs, 2);
	vcpu->page = page;
	vcpu->state = page_address(page);
	vcpu->task = get_task_struct(current);
	vcpu->ctx = ctx;
#ifdef CONFIG_RING2
	init_completion(&vcpu->trap_done);
	complete(&vcpu->trap_done);
#endif
	hrtimer_init(&vcpu->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
	vcpu->timer.function = gflux_vcpu_timer;
	init_irq_work(&vcpu->dead, gflux_vcpu_dead);
	INIT_WORK(&vcpu->free, gflux_vcpu_free);
	preempt_notifier_init(&vcpu->notifier, &gflux_vcpu_preempt_ops);
	err = xa_insert(&ctx->vcpus, vcpu->state->cpu, vcpu, GFP_KERNEL);
#ifdef CONFIG_RING2
	if (!err) {
		err = gflux_entry_map_state(ctx, page);
		if (err)
			xa_erase(&ctx->vcpus, vcpu->state->cpu);
	}
#endif
	if (err) {
		put_task_struct(vcpu->task);
		unpin_user_page(page);
		kfree(vcpu);
		module_put(THIS_MODULE);
		return err;
	}
	preempt_disable();
	preempt_notifier_register(&vcpu->notifier);
	local_irq_disable();
	gflux_switcher_load(vcpu);
	local_irq_enable();
	preempt_enable();
	return 0;
}

static void gflux_vcpu_unload(void *vcpu)
{
	if (this_cpu_read(gflux_switcher_cpu.vcpu) == vcpu)
		gflux_switcher_unload(NULL);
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
#ifdef CONFIG_RING2
	/* No new trap can start after unload. A sleeping fault may still
	 * hold a pointer to the bound root or to the mm context.
	 */
	wait_for_completion(&vcpu->trap_done);
#endif
	if (vcpu->aspace)
		gflux_aspace_put(vcpu->aspace);
	if (vcpu->task == current) {
		preempt_disable();
		preempt_notifier_unregister(&vcpu->notifier);
		preempt_enable();
		gflux_vcpu_put(vcpu);
	}
	gflux_vcpu_put(vcpu);
}

/* Consume the incoming reference and return only the evicted one. */
struct gflux_aspace *gflux_vcpu_set_aspace(struct gflux_vcpu *vcpu,
					 struct gflux_aspace *aspace)
{
	struct gflux_switcher_cpu *sw;
	struct gflux_aspace *old;
	unsigned long flags;

	local_irq_save(flags);
	sw = this_cpu_ptr(&gflux_switcher_cpu);
	if (sw->vcpu == vcpu)
		old = gflux_switcher_bind(sw, aspace);
	else
		old = xchg(&vcpu->aspace, aspace);
	local_irq_restore(flags);
	return old;
}

/* SYSCALL left hardware IRQs disabled, but host entry bookkeeping still
 * describes userspace. Only the publication itself runs with RCU watching.
 */
void noinstr gflux_switcher_publish(u32 count)
{
	struct gflux_switcher_cpu *sw = raw_cpu_ptr(&gflux_switcher_cpu);
	struct gflux_vcpu *vcpu = sw->vcpu;
#ifdef CONFIG_RING2_PKS
	struct gflux_aspace *aspace = gflux_pks_binding(sw)->aspace;
#else
	struct gflux_aspace *aspace = sw->active->aspace;
#endif

	lockdep_hardirqs_off(_RET_IP_);
	user_exit_irqoff();
	instrumentation_begin();
	trace_hardirqs_off_finish();
	gflux_pte_publish_run(vcpu->ctx, aspace, &vcpu->reserve,
			      &sw->state->publish, count);
	trace_hardirqs_on_prepare();
	lockdep_hardirqs_on_prepare();
	instrumentation_end();
	user_enter_irqoff();
	lockdep_hardirqs_on(_RET_IP_);
}

struct gflux_vcpu *gflux_current_vcpu(struct gflux_mm_ctx *ctx)
{
	/* The notifier reloads this task's vCPU on every schedule-in. */
	struct gflux_vcpu *vcpu = raw_cpu_read(gflux_switcher_cpu.vcpu);

	return vcpu && vcpu->ctx == ctx ? vcpu : NULL;
}

/* Wait in the host until a guest event is pending, like KVM's halt. */
long gflux_vcpu_halt(struct gflux_mm_ctx *ctx)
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
long gflux_vcpu_post(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_vcpu *target = xa_load(&ctx->vcpus, (u32)arg);
	unsigned int vector = arg >> 32;

	if (!target || vector >= BITS_PER_LONG)
		return -EINVAL;
	gflux_vcpu_raise(target, vector);
	return 0;
}

/* Arm the guest clock event of the calling host thread. */
long gflux_vcpu_timer_set(struct gflux_mm_ctx *ctx, unsigned long ns)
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

struct gflux_flush {
	struct gflux_aspace *aspace;
	unsigned long start, end;
};

static bool gflux_switcher_uses(int cpu, void *data)
{
	struct gflux_switcher_cpu *sw = per_cpu_ptr(&gflux_switcher_cpu, cpu);
	struct gflux_flush *flush = data;
	struct gflux_aspace *aspace = flush->aspace;
	unsigned int i;

	if (READ_ONCE(sw->guest) == aspace)
		return true;
	for (i = 0; i < SW_ROOT_COUNT; i++)
		if (READ_ONCE(sw->roots[i].aspace) == aspace)
			return true;
	return false;
}

/* A short revoke may keep the rest of a live tag. Do not revalidate
 * a binding which already needs a full flush.
 */
static void gflux_flush_root(unsigned long *cr3, const struct gflux_flush *flush)
{
	unsigned long va;

	if (flush->end && (*cr3 & X86_CR3_PCID_NOFLUSH) &&
	    cpu_feature_enabled(X86_FEATURE_INVPCID) && !READ_ONCE(flush->aspace->destroyed)) {
		for (va = flush->start; va < flush->end; va += PAGE_SIZE)
			invpcid_flush_one(*cr3 & X86_CR3_PCID_MASK, va);
	} else {
		*cr3 &= ~X86_CR3_PCID_NOFLUSH;
	}
}

static void gflux_switcher_flush_local(void *target)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);
	const struct gflux_flush *flush = target;
	struct gflux_aspace *aspace = flush->aspace;
	unsigned int i;

#ifdef CONFIG_RING2_PKS
	if (sw->guest == aspace)
		sw->guest_tag &= ~X86_CR3_PCID_NOFLUSH;
#endif
	/* A shared supervisor zap invalidates every PCID of this instance.
	 * The IPI runs on the host root. No slot may resume with stale PTEs.
	 */
	for (i = 0; i < SW_ROOT_COUNT; i++) {
		struct gflux_root *root = &sw->roots[i];

		if (sw->guest != aspace && root->aspace != aspace)
			continue;
		gflux_flush_root(&root->cr3, flush);
		if (root->aspace == aspace && READ_ONCE(aspace->destroyed)) {
			root->key = 0;
			if (sw->active != root) {
				WRITE_ONCE(root->aspace, NULL);
				gflux_aspace_put(aspace);
			}
		}
	}
#ifdef CONFIG_RING2_PKS
	if (READ_ONCE(aspace->destroyed))
		gflux_pks_select_root(sw);
#endif
}

/*
 * Host TLB shootdowns follow the host's loaded mm, which an application page
 * table never is. After revoking shadow PTEs, interrupt every CPU that may run
 * it and wait. Include inactive slots that BIND can select without an ioctl.
 */
void gflux_switcher_flush(struct gflux_aspace *aspace, unsigned long start, unsigned long end)
{
	struct gflux_flush flush = { aspace, start, end };

	on_each_cpu_cond(gflux_switcher_uses, gflux_switcher_flush_local, &flush, true);
}
