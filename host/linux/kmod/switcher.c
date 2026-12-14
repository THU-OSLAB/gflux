// SPDX-License-Identifier: GPL-2.0
/*
 * The switcher owns root slots and the active binding on each host CPU.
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
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include <linux/smp.h>

#include <asm/pgtable.h>
#include <asm/processor-flags.h>
#include <asm/tlbflush.h>

#include <asm/invpcid.h>
#include <gflux/linux/abi.h>

#include "switcher.h"
#include "entry/syscall.h"
#include "entry/idt.h"

static_assert(offsetof(struct gflux_switcher_cpu, active) == SW_ACTIVE);
static_assert(offsetof(struct gflux_switcher_cpu, roots) == SW_ROOTS);
static_assert(sizeof(struct gflux_root) == (1 << SW_ROOT_SHIFT));
static_assert(offsetof(struct gflux_root, cr3) == ROOT_CR3);
static_assert(offsetof(struct gflux_root, key) == ROOT_KEY);
static_assert((SW_ROOT_COUNT & (SW_ROOT_COUNT - 1)) == 0);
static_assert(offsetof(struct gflux_switcher_cpu, in_app) == SW_IN_APP);
static_assert(offsetof(struct gflux_switcher_cpu, retain) == SW_RETAIN);
static_assert(offsetof(struct gflux_switcher_cpu, state) == SW_STATE);
static_assert(offsetof(struct gflux_switcher_cpu, host_cr3) == SW_HOST_CR3);
static_assert(offsetof(struct gflux_switcher_cpu, scratch) == SW_SCRATCH);
static_assert(offsetof(struct gflux_switcher_cpu, self) == SW_SELF);
static_assert(offsetof(struct gflux_switcher_cpu, iret) == SW_IRET);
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
/* CR3_NOFLUSH when the CPU uses PCIDs, else 0. */
static unsigned long gflux_switcher_noflush __ro_after_init;
/* 64 minus the number of significant virtual address bits. */
u8 gflux_switcher_va_shift;

int __init gflux_switcher_init(void)
{
	int cpu, err;

	if (cpu_feature_enabled(X86_FEATURE_PCID))
		gflux_switcher_noflush = X86_CR3_PCID_NOFLUSH;
	gflux_switcher_va_shift = 64 - (__VIRTUAL_MASK_SHIFT + 1);
	err = gflux_idt_init();
	if (err)
		return err;
	for_each_possible_cpu(cpu)
		per_cpu(gflux_switcher_cpu, cpu).self = per_cpu_ptr(&gflux_switcher_cpu, cpu);
	err = gflux_vcpu_init();
	if (err)
		gflux_idt_exit();
	return err;
}

void gflux_switcher_exit(void)
{
	gflux_vcpu_exit();
	gflux_idt_exit();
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
	root->cr3 = aspace ? __sme_pa(aspace->root) | pcid : 0;
	/* Pair with destruction before it scans the resident CPU slots. */
	smp_mb();
	root->key = aspace && !READ_ONCE(aspace->destroyed) ? aspace->key : 0;
	sw->active = root;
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
void gflux_vcpu_load(struct gflux_vcpu *vcpu)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

	if (READ_ONCE(vcpu->released))
		return;
	sw->vcpu = vcpu;
	sw->state = vcpu->state;
	/* Linux has installed this task's mm before sched_in. A migration
	 * or reschedule obtains the new CPU's PCID here, never on RUN.
	 */
	sw->host_cr3 = __read_cr3();
	sw->retain = (sw->host_cr3 & X86_CR3_PCID_MASK) ? gflux_switcher_noflush : 0;
	sw->host_cr3 |= sw->retain;
	gflux_switcher_bind(sw, vcpu->aspace);
	gflux_syscall_load();
}

void gflux_vcpu_unload(void *vcpu)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

	if (sw->vcpu != vcpu)
		return;
	gflux_syscall_restore();
	gflux_drop_roots(sw);
	sw->state = NULL;
	sw->vcpu = NULL;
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
	struct gflux_aspace *aspace = sw->active->aspace;

	lockdep_hardirqs_off(_RET_IP_);
	user_exit_irqoff();
	instrumentation_begin();
	trace_hardirqs_off_finish();
	gflux_pte_publish_run(vcpu->ctx, aspace, &sw->state->publish, count);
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

	for (i = 0; i < SW_ROOT_COUNT; i++) {
		struct gflux_root *root = &sw->roots[i];

		if (root->aspace != aspace)
			continue;
		gflux_flush_root(&root->cr3, flush);
		if (READ_ONCE(aspace->destroyed)) {
			root->key = 0;
			/* Reuse this invalid slot before evicting a live binding.
			 * A replacement still starts with NOFLUSH clear.
			 */
			sw->next_root = i;
			if (sw->active != root) {
				WRITE_ONCE(root->aspace, NULL);
				gflux_aspace_put(aspace);
			}
		}
	}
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
