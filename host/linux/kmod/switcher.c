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

#include <asm/pgtable.h>
#include <asm/processor-flags.h>
#include <asm/tlbflush.h>

#include <asm/invpcid.h>
#include <gflux/linux/abi.h>

#include "switcher.h"
#include "entry/syscall.h"
#include "entry/idt.h"

static_assert(ARRAY_SIZE(((struct gflux_switcher_cpu *)0)->tags) <= GFLUX_TAG_COUNT);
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

#ifdef X86_CR3_PTI_PCID_USER_BIT
	/* Linux reserves the upper half of the PCID space in PTI builds.
	 * The module requires runtime PTI off. Otherwise use flushing loads.
	 */
	if (cpu_feature_enabled(X86_FEATURE_PCID))
		gflux_switcher_noflush = X86_CR3_PCID_NOFLUSH;
#endif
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

static void select_root(struct gflux_switcher_cpu *sw, u32 key)
{
	unsigned int index = READ_ONCE(sw->state->tag_hint) % ARRAY_SIZE(sw->tags);
	struct gflux_tag *tag = &sw->tags[index];
	struct gflux_aspace *next;
	bool hit;
	u64 gen;

	/* A pending event can stop RUN before the first CR3 load. Do not
	 * retain that assignment, or one marked for a full shootdown.
	 */
	if (sw->active && !(sw->app_cr3 & X86_CR3_PCID_NOFLUSH))
		WRITE_ONCE(sw->tags[sw->tag_index].aspace, NULL);

	next = tag->aspace;
	hit = next && next->key == key;
	if (!hit)
		next = xa_load(&sw->vcpu->ctx->aspaces, key);

	sw->key = 0;
	sw->app_cr3 = 0;
	/* RCU protects a lookup until both pointers are visible. Destruction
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
#ifdef X86_CR3_PTI_PCID_USER_BIT
	if (sw->retain) {
		struct gflux_tag_hints *hints = sw->vcpu->hints;

		sw->app_cr3 |= BIT(X86_CR3_PTI_PCID_USER_BIT) | index;
		if (hit && tag->generation == gen)
			sw->app_cr3 |= sw->retain;
		WRITE_ONCE(hints->generation[index], gen);
		WRITE_ONCE(hints->owner[index], key);
	}
#endif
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
	WRITE_ONCE(vcpu->hints->nr_tags, sw->retain ? ARRAY_SIZE(sw->tags) : 0);
	vcpu->hints->epoch++;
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
	memset(sw->vcpu->hints->owner, 0,
	       ARRAY_SIZE(sw->tags) * sizeof(sw->vcpu->hints->owner[0]));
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

/* A short revoke may keep the rest of a live tag. Do not revalidate
 * a binding which already needs a full flush.
 */
static void gflux_flush_root(unsigned long *cr3, const struct gflux_flush *flush)
{
	unsigned long va;

	if (flush->end && (*cr3 & X86_CR3_PCID_NOFLUSH) &&
	    cpu_feature_enabled(X86_FEATURE_INVPCID)) {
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

	if (!flush->destroy) {
		if (sw->active != aspace)
			return;
		gflux_flush_root(&sw->app_cr3, flush);
		if (sw->retain)
			WRITE_ONCE(sw->vcpu->hints->generation[sw->tag_index],
				   atomic64_read(&aspace->tlb_gen));
		return;
	}

	/* A subsequent assignment of any retired PCID must flush on load. */
	if (sw->active == aspace) {
		sw->key = 0;
		sw->app_cr3 = 0;
		WRITE_ONCE(sw->active, NULL);
	}
	/* The guest can suggest different tags for one root. */
	for (i = 0; i < ARRAY_SIZE(sw->tags); i++) {
		if (sw->tags[i].aspace != aspace)
			continue;
		WRITE_ONCE(sw->tags[i].aspace, NULL);
		WRITE_ONCE(sw->vcpu->hints->owner[i], 0);
	}
}

/* An inactive PCID cannot be loaded without comparing generations. */
void gflux_switcher_flush(struct gflux_aspace *aspace, unsigned long start, unsigned long end)
{
	struct gflux_flush flush = { aspace, start, end, READ_ONCE(aspace->destroyed) };

	atomic64_inc(&aspace->tlb_gen);
	smp_mb__after_atomic();
	on_each_cpu_cond(gflux_switcher_uses, gflux_switcher_flush_local, &flush, true);
}
