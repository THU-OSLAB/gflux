// SPDX-License-Identifier: GPL-2.0
/*
 * RUN selects the application root on the executing host CPU.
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

#include <asm/invpcid.h>
#include <asm/pgtable.h>
#include <asm/processor-flags.h>
#include <asm/tlbflush.h>

#include <gflux/abi.h>

#include "switcher.h"
#include "entry/idt.h"
#include "entry/syscall.h"

/*
 * With runtime PTI off, Linux allocates host mm PCIDs from the low half
 * (bit 11 clear). Setting bit 11 keeps application PCIDs disjoint from host
 * PCIDs regardless of whether the host kernel was built with PTI headers.
 */
#define GFLUX_PCID_USER_BIT BIT(11)

static_assert((GFLUX_PCID_USER_BIT & X86_CR3_PCID_MASK) == GFLUX_PCID_USER_BIT);
static_assert(GFLUX_PCID_TAGS <= (X86_CR3_PCID_MASK & ~GFLUX_PCID_USER_BIT));
static_assert(offsetof(struct gflux_switcher_cpu, app_cr3) == SW_APP_CR3);
static_assert(offsetof(struct gflux_switcher_cpu, key) == SW_KEY);
static_assert(offsetof(struct gflux_thread_state, root_id) == ST_ROOT_ID);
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

/*
 * Resolve `key` into a PCID slot on this CPU using a 2-way probe over
 * L1-resident `sw->tags[]`. Called with IRQs disabled under rcu_read_lock().
 */
static void select_root(struct gflux_switcher_cpu *sw, u32 key)
{
	unsigned int primary = key % GFLUX_PCID_TAGS;
	unsigned int second = (primary + 1) % GFLUX_PCID_TAGS;
	unsigned int index;
	struct gflux_tag *tag;
	struct gflux_aspace *next;
	bool hit;
	u64 gen;

	/*
	 * A pending event can stop RUN before the first CR3 load. Do not
	 * retain that assignment, or one marked for a full shootdown.
	 */
	if (sw->active && !(sw->app_cr3 & X86_CR3_PCID_NOFLUSH))
		WRITE_ONCE(sw->tags[sw->tag_index].aspace, NULL);

	if (sw->tags[primary].aspace && sw->tags[primary].aspace->key == key) {
		index = primary;
		hit = true;
	} else if (sw->tags[second].aspace && sw->tags[second].aspace->key == key) {
		index = second;
		hit = true;
	} else {
		index = sw->tags[primary].aspace ? second : primary;
		hit = false;
	}
	tag = &sw->tags[index];
	next = hit ? tag->aspace : xa_load(&sw->vcpu->ctx->aspaces, key);

	sw->key = 0;
	sw->app_cr3 = 0;
	/*
	 * RCU protects the lookup until both pointers are visible. Destruction
	 * marks the root dead before synchronously clearing every matching
	 * tag. Either the IPI waits for this CPU or we see destroyed here.
	 */
	WRITE_ONCE(tag->aspace, next);
	WRITE_ONCE(sw->active, next);
	if (!next)
		return;
	smp_mb();
	if (READ_ONCE(next->destroyed)) {
		WRITE_ONCE(tag->aspace, NULL);
		WRITE_ONCE(sw->active, NULL);
		return;
	}
	gen = atomic64_read(&next->tlb_gen);
	sw->key = key;
	sw->tag_index = index;
	sw->app_cr3 = __sme_pa(next->root);
	if (sw->retain) {
		sw->app_cr3 |= GFLUX_PCID_USER_BIT | index;
		if (hit && tag->generation == gen)
			sw->app_cr3 |= sw->retain;
	}
	tag->generation = gen;
}

/* Only the host mm is active when the scheduler loads a guest CPU. */
void gflux_vcpu_load(struct gflux_vcpu *vcpu)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

	if (READ_ONCE(vcpu->released))
		return;
	WRITE_ONCE(sw->vcpu, vcpu);
	sw->state = vcpu->state;
	sw->host_cr3 = __read_cr3();
	sw->retain = (sw->host_cr3 & X86_CR3_PCID_MASK) ? gflux_switcher_noflush : 0;
	sw->host_cr3 |= sw->retain;
	gflux_syscall_load();
}

void gflux_vcpu_unload(void *vcpu)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);

	if (sw->vcpu != vcpu)
		return;
	gflux_syscall_restore();
	WRITE_ONCE(sw->active, NULL);
	sw->key = 0;
	memset(sw->tags, 0, sizeof(sw->tags));
	sw->state = NULL;
	WRITE_ONCE(sw->vcpu, NULL);
}

/* A tag miss borrows the descriptor under RCU until select_root publishes it. */
void noinstr gflux_switcher_prepare(u32 count, u32 key)
{
	struct gflux_switcher_cpu *sw = raw_cpu_ptr(&gflux_switcher_cpu);

	lockdep_hardirqs_off(_RET_IP_);
	user_exit_irqoff();
	instrumentation_begin();
	trace_hardirqs_off_finish();
	if (sw->key != key) {
		rcu_read_lock();
		select_root(sw, key);
		rcu_read_unlock();
	}
	if (count && sw->key)
		gflux_pte_publish_run(sw->vcpu->ctx, sw->active, &sw->state->publish, count);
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
	u64 gen;
	bool destroy;
};

static bool gflux_switcher_uses(int cpu, void *data)
{
	struct gflux_switcher_cpu *sw = per_cpu_ptr(&gflux_switcher_cpu, cpu);
	struct gflux_flush *flush = data;
	unsigned int i;

	if (READ_ONCE(sw->active) == flush->aspace)
		return true;
	if (!flush->destroy || !READ_ONCE(sw->vcpu))
		return false;
	for (i = 0; i < ARRAY_SIZE(sw->tags); i++)
		if (READ_ONCE(sw->tags[i].aspace) == flush->aspace)
			return true;
	return false;
}

/*
 * A short revoke may keep the rest of a live tag via invpcid_flush_one().
 * Do not revalidate a binding which already needs a full flush.
 * Returns true if the tag remained valid (NOFLUSH kept).
 */
static bool gflux_flush_root(unsigned long *cr3, const struct gflux_flush *flush)
{
	unsigned long va;

	if (flush->end && (*cr3 & X86_CR3_PCID_NOFLUSH) &&
	    cpu_feature_enabled(X86_FEATURE_INVPCID)) {
		for (va = flush->start; va < flush->end; va += PAGE_SIZE)
			invpcid_flush_one(*cr3 & X86_CR3_PCID_MASK, va);
		return true;
	}
	*cr3 &= ~X86_CR3_PCID_NOFLUSH;
	return false;
}

static void gflux_switcher_flush_local(void *target)
{
	struct gflux_switcher_cpu *sw = this_cpu_ptr(&gflux_switcher_cpu);
	const struct gflux_flush *flush = target;
	struct gflux_aspace *aspace = flush->aspace;
	unsigned int i;

	if (!flush->destroy) {
		if (sw->active != aspace)
			return;
		if (gflux_flush_root(&sw->app_cr3, flush)) {
			struct gflux_tag *tag = &sw->tags[sw->tag_index];

			/*
			 * Only advance the retained generation for an exact
			 * single-step flush; any concurrent bump forces a full
			 * flush on next root switch-back.
			 */
			if (tag->generation + 1 == flush->gen)
				tag->generation = flush->gen;
		}
		return;
	}

	/* A subsequent assignment of any retired PCID must flush on load. */
	if (sw->active == aspace) {
		sw->key = 0;
		sw->app_cr3 = 0;
		WRITE_ONCE(sw->active, NULL);
	}
	/* Clear every retained PCID slot referencing this destroyed root. */
	for (i = 0; i < ARRAY_SIZE(sw->tags); i++) {
		if (sw->tags[i].aspace == aspace)
			WRITE_ONCE(sw->tags[i].aspace, NULL);
	}
}

/*
 * Advance tlb_gen and synchronize every CPU holding this root.
 * Inactive PCIDs compare tag->generation against tlb_gen on next select_root().
 */
void gflux_switcher_flush(struct gflux_aspace *aspace, unsigned long start, unsigned long end)
{
	struct gflux_flush flush = {
		.aspace = aspace,
		.start = start,
		.end = end,
		/* Full barrier orders tlb_gen increment before target CPU checks. */
		.gen = atomic64_inc_return(&aspace->tlb_gen),
		.destroy = READ_ONCE(aspace->destroyed),
	};

	on_each_cpu_cond(gflux_switcher_uses, gflux_switcher_flush_local, &flush, true);
}
