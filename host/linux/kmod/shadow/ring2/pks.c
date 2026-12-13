// SPDX-License-Identifier: GPL-2.0
/* Supervisor protection for the CPL2 entry. */
#include <linux/mm.h>
#include <linux/context_tracking.h>
#include <asm/cpu_entry_area.h>
#include <asm/processor.h>
#include "mm.h"
#include "switcher.h"
#include "pks.h"

/* An IST entry can precede SWAPGS. CPUNODE selects the real Linux TSS. */
static_assert(offsetof(struct x86_hw_tss, ist) == PKS_TSS_IST);
struct x86_hw_tss *gflux_host_tss[NR_CPUS] __ro_after_init;

/* Every instance uses the same CPU-local virtual addresses for its
 * own state pages. The read-only TSS contains only those addresses.
 * Keep the whole K2 page separate from unrelated per-CPU data.
 */
struct entry_tss {
	struct x86_hw_tss hw;
} __aligned(PAGE_SIZE);

static struct entry_tss __percpu *gflux_entry_tss __ro_after_init;

int __init gflux_pks_init_tss(void)
{
	int cpu;

	gflux_entry_tss = alloc_percpu(struct entry_tss);
	if (!gflux_entry_tss)
		return -ENOMEM;
	for_each_possible_cpu(cpu) {
		struct x86_hw_tss *tss = &per_cpu_ptr(gflux_entry_tss, cpu)->hw;
		struct gflux_switcher_cpu *sw = per_cpu_ptr(&gflux_switcher_cpu, cpu);
		int i;

		gflux_host_tss[cpu] = &per_cpu(cpu_tss_rw, cpu).x86_tss;
		tss->io_bitmap_base = IO_BITMAP_OFFSET_INVALID;
		tss->sp0 = (unsigned long)sw->entry_page + ENTRY_RSP0;
		for (i = 0; i <= IST_INDEX_MCE; i++)
			tss->ist[i] = tss->sp0 + (i + 1) * ENTRY_IST_SIZE;
	}
	return 0;
}

void gflux_pks_free_tss(void)
{
	free_percpu(gflux_entry_tss);
}

int gflux_pks_map_cpu(struct gflux_mm_ctx *ctx, int cpu)
{
	struct cpu_entry_area *cea = get_cpu_entry_area(cpu);
	struct entry_tss *tss = per_cpu_ptr(gflux_entry_tss, cpu);

	return gflux_entry_page(ctx, (unsigned long)&cea->tss,
				slow_virt_to_phys(tss), PAGE_KERNEL_RO);
}

/* Small working sets keep the direct CPL2 return. With more than four
 * resident applications, share kernel translations across app PCIDs.
 * This is a performance policy only; both paths use non-global leaves.
 */
void gflux_pks_select_root(struct gflux_switcher_cpu *sw)
{
	unsigned int i, live = 0;

	for (i = 0; i < SW_ROOT_COUNT; i++)
		live += !!sw->roots[i].key;
	sw->shared_root = sw->guest_tag && live > 4;
}

/* IRQs stay disabled during the register-only service. */
long noinstr gflux_pks_revoke(u32 key, unsigned long va, unsigned long nr, u64 epoch)
{
	struct gflux_switcher_cpu *sw = raw_cpu_ptr(&gflux_switcher_cpu);
	struct gflux_root *root = gflux_pks_binding(sw);
	long ret;

	if (!key || root->key != key)
		return -EAGAIN;

	lockdep_hardirqs_off(_RET_IP_);
	user_exit_irqoff();
	instrumentation_begin();
	trace_hardirqs_off_finish();
	ret = gflux_pte_revoke_local(sw->vcpu->ctx, root, va, nr, epoch);
	trace_hardirqs_on_prepare();
	lockdep_hardirqs_on_prepare();
	instrumentation_end();
	user_enter_irqoff();
	lockdep_hardirqs_on(_RET_IP_);
	return ret;
}
