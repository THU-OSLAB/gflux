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

/* Only use modified optimization for an initialized task-owned image.
 * Signal import and kernel-FPU users mark NEED_FPU_LOAD before changing it;
 * hardware XRSTOR_INFO also prevents elision for a different restore area.
 * Temporary/nested exception frames continue to use self-contained XSAVE.
 */
void gflux_save_task_xstate(struct task_struct *task)
{
	struct xregs_state *xstate = task_xstate(task);
	u64 mask = GFLUX_XSAVE_MASK;
	int error;
	bool control_only = task->thread.call_fp_control_saved;

	task->thread.call_fp_control_saved = false;
	/* A pooled CALL return did not XRSTOR its software-modified image.
	 * XSAVEOPT may elide unchanged components associated with that area;
	 * materialize them fully before using modified optimization again.
	 */
	if (control_only || !boot_cpu_has(X86_FEATURE_XSAVEOPT)) {
		save_xstate_full(xstate);
		return;
	}
	XSTATE_OP(XSAVEOPT, xstate, (u32)mask, (u32)(mask >> 32), error);
	WARN_ON_ONCE(error);
}

/* A SysV C call may clobber vector/x87 data, but never another task's
 * FP controls. Retain an initialized task-private image (never the incoming
 * task's live registers) and update its actual control state before
 * restoring it on return. Application syscalls, faults and tracing stay exact.
 */
void gflux_save_call_fp_control(struct task_struct *task)
{
	struct xregs_state *xstate = task_xstate(task);
	u16 cw;
	u32 mxcsr;

	asm volatile("fnstcw %0; stmxcsr %1"
		: "=m"(cw), "=m"(mxcsr) : : "memory");
	/* Vector/x87 data and status are caller-clobbered. A standard XRSTOR
	 * loads MXCSR whenever its SSE/AVX request bits are set, independently
	 * of XSTATE_BV. An empty x87 stack retains only a non-default CW.
	 * Initializing vectors also guarantees isolation at a different-mm
	 * return, without retaining an obsolete vector payload in the header.
	 */
	xstate->header.xfeatures = cw != 0x37f ? XFEATURE_MASK_FP : 0;
	xstate->i387.cwd = cw;
	xstate->i387.swd = 0;
	xstate->i387.twd = 0;
	xstate->i387.fop = 0;
	xstate->i387.rip = 0;
	xstate->i387.rdp = 0;
	xstate->i387.mxcsr = mxcsr;
	task->thread.call_fp_control_saved = true;
}

DEFINE_PER_CPU(bool, in_kernel_fpu);

/*
 * Softirqs stay disabled in task context, so none can run at an
 * interrupt-enable point inside the section and reuse the registers; a hard
 * interrupt taken there sees in_kernel_fpu through irq_fpu_usable().
 */
void kernel_fpu_begin_mask(unsigned int kfpu_mask)
{
	if (!irqs_disabled())
		local_bh_disable();
	this_cpu_write(in_kernel_fpu, true);
	current->thread.call_fp_control_saved = false;

	if (!test_thread_flag(TIF_NEED_FPU_LOAD) &&
	    test_thread_flag(TIF_USER)) {
		save_xstate_full(task_xstate(current));
		set_thread_flag(TIF_NEED_FPU_LOAD);
	}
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
	this_cpu_write(in_kernel_fpu, false);
	if (!irqs_disabled())
		local_bh_enable();
}
EXPORT_SYMBOL_GPL(kernel_fpu_end);

int copy_fpstate(struct task_struct *p)
{
	struct xregs_state *child_xstate = task_xstate(p);
	struct xregs_state *current_xstate = task_xstate(current);

	p->thread.call_fp_control_saved = false;
	current->thread.call_fp_control_saved = false;
	/* Materialize live user state before copying it into the child. */
	if (!test_thread_flag(TIF_NEED_FPU_LOAD)) {
		save_xstate_full(current_xstate);
		set_thread_flag(TIF_NEED_FPU_LOAD);
	}
	memcpy(child_xstate, current_xstate, gflux_xstate_copy_size);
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
