// SPDX-License-Identifier: GPL-2.0
/*
 * The shadow switcher owns root slots, IDT aliases and the active
 * binding on each host CPU.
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
#include "entry/syscall.h"

#ifdef CONFIG_GFLUX_PKS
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
pgd_t *gflux_kernel_pgd __ro_after_init;
/* CR3_NOFLUSH when the CPU uses PCIDs, else 0. */
static unsigned long gflux_switcher_noflush __ro_after_init;
/* 64 minus the number of significant virtual address bits. */
u8 gflux_switcher_va_shift;

/* The IDT page an application page table maps at the CPU entry area. */
gate_desc gflux_switcher_idt[256] __aligned(PAGE_SIZE);
extern const char gflux_switcher_stubs[];
static void gate_set_offset(gate_desc *gate, unsigned long address)
{
	gate->offset_low = (u16)address;
	gate->offset_middle = (u16)(address >> 16);
	gate->offset_high = (u32)(address >> 32);
}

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
	struct mm_struct *kernel_mm = (void *)gflux_lookup_symbol("init_mm");
	struct desc_ptr host_desc;
	int cpu, err;

	if (!kernel_mm)
		return -ENOENT;
	gflux_kernel_pgd = kernel_mm->pgd;

	store_idt(&host_desc);
	if (!host_desc.address || host_desc.size != sizeof(gflux_switcher_idt) - 1) {
		pr_err("switcher requires an IDT-based host kernel (boot with fred=off)\n");
		return -EOPNOTSUPP;
	}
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
#ifdef CONFIG_RING2
	err = gflux_ring2_init();
#else
	err = gflux_ring3_init(&host_desc);
#endif
	if (err)
		return err;
	for_each_possible_cpu(cpu)
		per_cpu(gflux_switcher_cpu, cpu).self = per_cpu_ptr(&gflux_switcher_cpu, cpu);
	err = gflux_vcpu_init();
#ifndef CONFIG_RING2
	if (err)
		gflux_ring3_exit();
#endif
	return err;
}

void gflux_switcher_exit(void)
{
	gflux_vcpu_exit();
#ifndef CONFIG_RING2
	gflux_ring3_exit();
#endif
}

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
#ifdef CONFIG_GFLUX_PKS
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
#ifdef CONFIG_GFLUX_PKS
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
	gflux_syscall_load();
}

static void gflux_switcher_unload(struct task_struct *next)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

	gflux_syscall_restore();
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
	gflux_shadow_reserve_free(&vcpu->binding.reserve);
	gflux_vcpu_free_state(vcpu);
	/* Module exit waits for this work item before the text goes away. */
	module_put(THIS_MODULE);
}

static void gflux_vcpu_put(struct gflux_vcpu *vcpu)
{
	if (refcount_dec_and_test(&vcpu->binding.refs))
		queue_work(gflux_vcpu_reaper, &vcpu->free);
}

/* The scheduler holds its runqueue lock; drop the task's reference later. */
static void gflux_vcpu_dead(struct irq_work *work)
{
	gflux_vcpu_put(container_of(work, struct gflux_vcpu, dead));
}

void gflux_vcpu_load(struct gflux_vcpu *vcpu)
{
	/* Release IPIs every CPU after setting released. */
	if (!READ_ONCE(vcpu->binding.released))
		gflux_switcher_load(vcpu);
#ifdef CONFIG_RING2
	else
		gflux_ring2_restore_cr4(this_cpu_ptr(&gflux_switcher_cpu));
#endif
}

void gflux_vcpu_unload(struct gflux_vcpu *vcpu, struct task_struct *next)
{
	if (this_cpu_read(gflux_switcher_cpu.vcpu) == vcpu)
		gflux_switcher_unload(next);
}

int gflux_vcpu_register(struct gflux_mm_ctx *ctx, unsigned long state)
{
	struct gflux_vcpu *vcpu;
	int err;

	if (raw_cpu_read(gflux_switcher_cpu.vcpu))
		return -EBUSY;
	vcpu = gflux_vcpu_alloc(ctx, state);
	if (IS_ERR(vcpu))
		return PTR_ERR(vcpu);
#ifdef CONFIG_RING2
	if (IS_ENABLED(CONFIG_GFLUX_PKS) && !READ_ONCE(vcpu->state->publish.switch_root)) {
		gflux_vcpu_free_state(vcpu);
		return -EPROTO;
	}
	vcpu->state->publish.switch_root = 0;
#endif
	/* The preempt notifier outlives the context while the task lives. */
	__module_get(THIS_MODULE);
	/* One reference for the context, one for the host task. */
	refcount_set(&vcpu->binding.refs, 2);
#ifdef CONFIG_RING2
	init_completion(&vcpu->trap_done);
	complete(&vcpu->trap_done);
#endif
	init_irq_work(&vcpu->dead, gflux_vcpu_dead);
	INIT_WORK(&vcpu->free, gflux_vcpu_free);
	err = xa_insert(&ctx->vcpus, vcpu->state->cpu, vcpu, GFP_KERNEL);
#ifdef CONFIG_RING2
	if (!err) {
		err = gflux_entry_map_state(ctx, vcpu->page);
		if (err)
			xa_erase(&ctx->vcpus, vcpu->state->cpu);
	}
#endif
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

static void unload_ipi(void *vcpu)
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
	WRITE_ONCE(vcpu->binding.released, true);
	hrtimer_cancel(&vcpu->timer);
	/*
	 * A CPU in sched_in either saw released before loading, or loaded with
	 * interrupts off and takes this IPI afterwards.
	 */
	on_each_cpu(unload_ipi, vcpu, true);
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
		gflux_vcpu_stop(vcpu);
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
#ifdef CONFIG_GFLUX_PKS
	struct gflux_aspace *aspace = gflux_pks_binding(sw)->aspace;
#else
	struct gflux_aspace *aspace = sw->active->aspace;
#endif

	lockdep_hardirqs_off(_RET_IP_);
	user_exit_irqoff();
	instrumentation_begin();
	trace_hardirqs_off_finish();
	gflux_pte_publish_run(vcpu->ctx, aspace, &vcpu->binding.reserve,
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

#ifdef CONFIG_GFLUX_PKS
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
#ifdef CONFIG_GFLUX_PKS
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
