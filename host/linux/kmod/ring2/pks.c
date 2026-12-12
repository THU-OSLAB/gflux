// SPDX-License-Identifier: GPL-2.0
/* Supervisor protection for the CPL2 entry. */
#include <linux/mm.h>
#include <linux/context_tracking.h>
#include <linux/cpuhotplug.h>
#include <asm/cpu_entry_area.h>
#include <asm/processor.h>
#include "cpu_regs.h"
#include "mm.h"
#include "switcher.h"
#include "pks.h"

/* An IST entry can precede SWAPGS. CPUNODE selects the real Linux TSS. */
static_assert(offsetof(struct x86_hw_tss, ist) == PKS_TSS_IST);
struct x86_hw_tss *gflux_host_tss[NR_CPUS];

static int check_cpu(unsigned int cpu)
{
	u32 a, b, c, d;
	u64 pkrs;

	cpuid_count(7, 0, &a, &b, &c, &d);
	if (!(c & BIT(31)) || !(read_cr0() & X86_CR0_WP) ||
	    (__read_cr4() & GFLUX_CR4_PKS) ||
	    gflux_rdmsr_safe(GFLUX_PKRS_MSR, &pkrs) || pkrs) {
		pr_err("gflux: CPU %u requires available PKS and CR0.WP\n", cpu);
		return -ENODEV;
	}
	gflux_host_tss[cpu] = &per_cpu(cpu_tss_rw, cpu).x86_tss;
	return 0;
}

static int pks_state;

int __init gflux_pks_init(void)
{
	pks_state = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "gflux/pks:online",
				      check_cpu, NULL);
	return min(pks_state, 0);
}

void gflux_pks_exit(void)
{
	cpuhp_remove_state(pks_state);
}

/* RSP0 and the four IST gates need writable hardware frames even before
 * the first instruction. A private TSS directs them to disjoint slices
 * of this instance's scratch page. Linux stacks remain at key zero.
 */
int gflux_pks_map_cpu(struct gflux_mm_ctx *ctx, int cpu)
{
	struct gflux_switcher_cpu *sw = per_cpu_ptr(&gflux_switcher_cpu, cpu);
	unsigned long scratch = (unsigned long)&sw->scratch;
	struct cpu_entry_area *cea = get_cpu_entry_area(cpu);
	struct x86_hw_tss *tss;
	struct page *page;
	int i, err;

	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!page)
		return -ENOMEM;
	list_add(&page->lru, &ctx->entry_pages);
	err = gflux_entry_page(ctx, scratch, __pa(page_address(page)), PAGE_KERNEL);
	if (err)
		return err;
	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!page)
		return -ENOMEM;
	list_add(&page->lru, &ctx->entry_pages);
	tss = page_address(page);
	tss->io_bitmap_base = IO_BITMAP_OFFSET_INVALID;
	tss->sp0 = scratch + 1024;
	for (i = 0; i <= IST_INDEX_MCE; i++)
		tss->ist[i] = tss->sp0 + (i + 1) * 512;
	return gflux_entry_page(ctx, (unsigned long)&cea->tss, __pa(page_address(page)),
				PAGE_KERNEL_RO);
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
