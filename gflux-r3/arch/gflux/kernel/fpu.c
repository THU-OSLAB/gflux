// SPDX-License-Identifier: GPL-2.0
/* Task-owned FPU lifecycle, shared by IRQ, exception and syscall entries. */
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/preempt.h>

#include <asm/cpufeature.h>
#include <asm/cpuid.h>
#include <asm/fpu.h>
#include <asm/processor.h>

void kernel_fpu_begin(void)
{
	preempt_disable();

	if (!test_thread_flag(TIF_NEED_FPU_LOAD) &&
	    test_thread_flag(TIF_USER)) {
		save_xstate_full(task_xstate(current));
		set_thread_flag(TIF_NEED_FPU_LOAD);
	}
}

void kernel_fpu_end(void)
{
	preempt_enable();
}

int copy_fpstate(struct task_struct *p)
{
	struct xregs_state *child_xstate = task_xstate(p);
	struct xregs_state *current_xstate = task_xstate(current);

	/* Eager entry saves must survive fork's kernel work and scheduling. */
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

static void get_cpu_fpu_features(struct cpuinfo_x86 *c)
{
	unsigned int eax, ebx, ecx, edx;

	/*
	 * Find user xstates supported by the processor.
	 */
	cpuid_count(XSTATE_CPUID, 0, &eax, &ebx, &ecx, &edx);
	c->xstate_features = eax + ((u64)edx << 32);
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
