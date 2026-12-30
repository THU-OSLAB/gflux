// SPDX-License-Identifier: GPL-2.0
/* Task-owned FPU lifecycle, shared by IRQ, exception and syscall entries. */
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/bottom_half.h>
#include <linux/preempt.h>

#include <asm/cpufeature.h>
#include <asm/cpuid.h>
#include <asm/fpu/api.h>
#include <asm/fpu/xcr.h>
#include <asm/processor.h>

/*
 * Save task's live hardware FPU registers into task_xstate and mark them
 * needing reload on the next return to user mode. Used when hardware
 * registers are about to be repurposed (context switch, kernel SIMD).
 */
void gflux_fpu_save(struct task_struct *task)
{
	preempt_disable();
	if (!test_tsk_thread_flag(task, TIF_NEED_FPU_LOAD) &&
	    test_tsk_thread_flag(task, TIF_USER)) {
		save_xstate_full(task_xstate(task));
		set_tsk_thread_flag(task, TIF_NEED_FPU_LOAD);
	}
	preempt_enable();
}

/*
 * Snapshot current's live hardware FPU registers into task_xstate without
 * invalidating hardware ownership, avoiding an extra XRSTOR on user return.
 */
void gflux_fpu_sync(void)
{
	preempt_disable();
	if (!test_thread_flag(TIF_NEED_FPU_LOAD) &&
	    test_thread_flag(TIF_USER))
		save_xstate_full(task_xstate(current));
	preempt_enable();
}

DEFINE_PER_CPU(enum gflux_kfpu_state, gflux_kfpu_state);

/*
 * Softirqs stay disabled in task context, so none can run at an
 * interrupt-enable point inside the section and reuse the registers; a hard
 * interrupt taken there sees gflux_kfpu_state != GFLUX_KFPU_NONE via
 * irq_fpu_usable().
 */
void kernel_fpu_begin_mask(unsigned int kfpu_mask)
{
	enum gflux_kfpu_state state = irqs_disabled() ? GFLUX_KFPU_PREEMPT_OFF :
							GFLUX_KFPU_BH_OFF;

	if (state == GFLUX_KFPU_BH_OFF)
		local_bh_disable();
	else
		preempt_disable();
	WARN_ON_ONCE(this_cpu_read(gflux_kfpu_state) != GFLUX_KFPU_NONE);
	this_cpu_write(gflux_kfpu_state, state);

	gflux_fpu_save(current);
	/* The saved application controls may unmask exceptions or change rounding. */
	if (likely(kfpu_mask & KFPU_MXCSR)) {
		u32 mxcsr = MXCSR_DEFAULT;

		asm volatile("ldmxcsr %0" : : "m"(mxcsr));
	}
	if (unlikely(kfpu_mask & KFPU_387))
		asm volatile("fninit");
}
EXPORT_SYMBOL_GPL(kernel_fpu_begin_mask);

void kernel_fpu_end(void)
{
	enum gflux_kfpu_state state = this_cpu_read(gflux_kfpu_state);

	WARN_ON_ONCE(state == GFLUX_KFPU_NONE);
	this_cpu_write(gflux_kfpu_state, GFLUX_KFPU_NONE);
	if (state == GFLUX_KFPU_BH_OFF)
		local_bh_enable();
	else
		preempt_enable();
}
EXPORT_SYMBOL_GPL(kernel_fpu_end);

int copy_fpstate(struct task_struct *p)
{
	/* Materialize live user state before copying it into the child. */
	gflux_fpu_sync();
	memcpy(task_xstate(p), task_xstate(current), gflux_xstate_copy_size);
	set_tsk_thread_flag(p, TIF_NEED_FPU_LOAD);
	return 0;
}

union fpregs_state init_task_xstate __aligned(PAGE_SIZE) = {
	.xsave.i387.cwd = 0x37f,
	.xsave.i387.mxcsr = MXCSR_DEFAULT,
};
unsigned int gflux_xstate_copy_size __ro_after_init = sizeof(struct xregs_state);

/*
 * Although we spell it out in here, the Processor Trace
 * xfeature is completely unused.  We use other mechanisms
 * to save/restore PT state in Linux.
 */
static const char *xfeature_names[] = {
	"x87 floating point registers",
	"SSE registers",
	"AVX registers",
	"MPX bounds registers",
	"MPX CSR",
	"AVX-512 opmask",
	"AVX-512 Hi256",
	"AVX-512 ZMM_Hi256",
	"Processor Trace (unused)",
	"Protection Keys User registers",
	"PASID state",
	"Control-flow User registers",
	"Control-flow Kernel registers (unused)",
	"unknown xstate feature",
	"unknown xstate feature",
	"unknown xstate feature",
	"unknown xstate feature",
	"AMX Tile config",
	"AMX Tile data",
	"unknown xstate feature",
};

/*
 * Return whether the system supports a given xfeature.
 *
 * Also return the name of the (most advanced) feature that the caller requested:
 */
int cpu_has_xfeatures(u64 xfeatures_needed, const char **feature_name)
{
	u64 xfeatures_missing = xfeatures_needed &
				~boot_cpu_data.xstate_features;

	if (unlikely(feature_name)) {
		long xfeature_idx, max_idx;
		u64 xfeatures_print;
		/*
		 * So we use FLS here to be able to print the most advanced
		 * feature that was requested but is missing. So if a driver
		 * asks about "XFEATURE_MASK_SSE | XFEATURE_MASK_YMM" we'll print the
		 * missing AVX feature - this is the most informative message
		 * to users:
		 */
		if (xfeatures_missing)
			xfeatures_print = xfeatures_missing;
		else
			xfeatures_print = xfeatures_needed;

		xfeature_idx = fls64(xfeatures_print) - 1;
		max_idx = ARRAY_SIZE(xfeature_names) - 1;
		xfeature_idx = min(xfeature_idx, max_idx);

		*feature_name = xfeature_names[xfeature_idx];
	}

	if (xfeatures_missing)
		return 0;

	return 1;
}
EXPORT_SYMBOL_GPL(cpu_has_xfeatures);

/*
 * The usable xstates are the ones the privileged layer enabled in XCR0, a
 * subset of what CPUID reports; feature users check both.
 */
static void get_cpu_fpu_features(struct cpuinfo_x86 *c)
{
	c->xstate_features = xgetbv(XCR_XFEATURE_ENABLED_MASK);
}

static void get_gflux_xstate_copy_size(void)
{
	unsigned int size = sizeof(struct xregs_state);
	u64 mask = GFLUX_XSAVE_MASK;
	int feature;

	for (feature = FIRST_EXTENDED_XFEATURE; feature < XFEATURE_MAX;
	     feature++) {
		u32 eax, ebx, ecx, edx;
		u64 bit = BIT_ULL(feature);

		if (!(mask & bit))
			continue;

		cpuid_count(XSTATE_CPUID, feature, &eax, &ebx, &ecx, &edx);
		if (!eax)
			continue;

		size = max(size, ebx + eax);
	}

	gflux_xstate_copy_size = min_t(unsigned int, size,
				       sizeof(union fpregs_state));
}


void __init gflux_fpu_init_cpu(struct cpuinfo_x86 *cpu)
{
	get_cpu_fpu_features(cpu);
	get_gflux_xstate_copy_size();
}
