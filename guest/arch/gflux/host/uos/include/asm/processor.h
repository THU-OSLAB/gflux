/* The guest owns task state, address limits and CPUID capability data. */
#ifndef _ASM_GFLUX_PROCESSOR_H
#define _ASM_GFLUX_PROCESSOR_H

#ifndef __ASSEMBLY__

#include <asm/cpufeatures.h>
#include <asm/host_call.h>

/* CPU identification and capability flags. */
struct cpuinfo_x86 {
	union {
		struct {
			__u8	x86_model;
			/* CPU family */
			__u8	x86;
			/* CPU vendor */
			__u8	x86_vendor;
			__u8	x86_reserved;
		};
		/* combined vendor, family, model */
		__u32		x86_vfm;
	};
	__u8 		x86_stepping;
	__u8 		x86_virt_bits;
	__u8 		x86_phys_bits;
	/* Max extended CPUID function supported: */
	__u32 		extended_cpuid_level;
	/* Maximum supported CPUID level, -1=no CPUID: */
	int 		cpuid_level;
	union {
		__u32 			x86_capability[NCAPINTS + NBUGINTS];
		unsigned long 	x86_capability_alignment;
	};
	char 		x86_vendor_id[16];
	char 		x86_model_id[64];
	int			x86_power;
	u32 		microcode;
	__u64 		xstate_features;
} __randomize_layout;

#define X86_VENDOR_INTEL 	0
#define X86_VENDOR_CYRIX 	1
#define X86_VENDOR_AMD 		2
#define X86_VENDOR_UMC 		3
#define X86_VENDOR_CENTAUR 	5
#define X86_VENDOR_TRANSMETA 7
#define X86_VENDOR_NSC 		8
#define X86_VENDOR_HYGON 	9
#define X86_VENDOR_ZHAOXIN 	10
#define X86_VENDOR_VORTEX 	11
#define X86_VENDOR_NUM 	12

#define X86_VENDOR_UNKNOWN 0xff

/*
 * capabilities of CPUs
 */
extern struct cpuinfo_x86 boot_cpu_data;
#define cpu_info boot_cpu_data
#define cpu_data(cpu) boot_cpu_data

/*
 * Query the presence of one or more xfeatures. Works on any legacy CPU as well.
 *
 * If 'feature_name' is set then put a human-readable description of
 * the feature there as well - this can be used to print error (or success)
 * messages.
 */
extern int cpu_has_xfeatures(u64 xfeatures_mask, const char **feature_name);

#include <asm/ptrace.h>

/* REP NOP (PAUSE) is a good thing to insert into busy-wait loops. */
static __always_inline void rep_nop(void)
{
	asm volatile("rep; nop" ::: "memory");
}

void gflux_relax_events(void);

/* Guest kernel events are cooperative, including during synchronous IPI waits. */
static __always_inline void cpu_relax(void)
{
	rep_nop();
#ifndef BUILD_VDSO
	gflux_relax_events();
#endif
}

static inline unsigned long __get_wchan(struct task_struct *p)
{
	return 0;
}

void flush_thread(void);

struct thread_struct {
	unsigned long sp;
	/*
	 * Application FS base. The register holds it while the task runs; this
	 * copy is current only while the task is switched out.
	 */
	unsigned long fsbase;
	/* Application GS base, loaded by the switcher. */
	unsigned long gsbase;
	struct pt_regs *regs;
	/* Linux application signal-frame diagnostics, not a deferred host fault. */
	unsigned long trap_nr;
	unsigned long error_code;
	unsigned long cr2;
	/* C ABI SIMD values are caller-clobbered; FP controls stay task-owned. */
	bool call_fpu_discardable;
	bool call_fp_control_saved;
};

#define GET_TSC_CTL(adr) get_tsc_mode((adr))
#define SET_TSC_CTL(val) set_tsc_mode((val))

int get_tsc_mode(unsigned long adr);
int set_tsc_mode(unsigned int val);

extern unsigned long __end_init_task[];

#define INIT_THREAD                                                        \
	{                                                                  \
		.sp = (unsigned long)&__end_init_task -                    \
		      sizeof(struct pt_regs),                              \
		.fsbase = 0,                                               \
		.gsbase = 0,                                               \
		.regs = (void *)&__end_init_task - sizeof(struct pt_regs), \
	}

extern void fill_cpuinfo(struct cpuinfo_x86 *c);

/*
 * The task's kernel stack. Its top page holds the saved xstate; the canonical
 * pt_regs slot below it is where the switcher resumes the application, or a
 * guest-kernel exception, after the host returns through gflux_kernel_entry.
 */
#define task_xstate(p) (task_stack_page(p) + THREAD_SIZE - PAGE_SIZE)
#define task_stack_top(p) ((unsigned long)(task_xstate(p)))
#define task_sys_regs(p) ((void *)task_stack_top(p) - sizeof(struct pt_regs))
#define task_pt_regs(p) (p->thread.regs)

/* write gs base */
static __always_inline void wrgsbase(u64 val)
{
	/* Route this GS update through host instead of a CPL3 WRGSBASE. */
	if (gflux_abi_syscall1(GFLUX_HOST_SYSCALL_SET_GSBASE, val))
		__builtin_trap();
}

static inline void wrfsbase(u64 val)
{
	asm volatile("wrfsbase %0" : : "r"(val));
}

static inline u64 rdfsbase(void)
{
	u64 val;

	asm volatile("rdfsbase %0" : "=r"(val));

	return val;
}

#endif /* __ASSEMBLY__ */

#ifndef __ASSEMBLY__
struct mm_struct;
#endif

/*
 * Default System Memory Map on gflux
 *
 * We assume no memory region overlaps with mapped regions of
 * the address space. Data and code sections are located out of
 * the directly mapped memory.
 *
 * 0x0000_0000_0000 .. 0x6000_0000_0000: application (PGD slots 0..191)
 * 0x6800_0000_0000 .. 0x7000_0000_0000: vmalloc/modules
 * 0x7000_0000_0000 + physical: guest image and allocated RAM
 * The upper canonical half is reserved for supervisor-only host mappings.
 */

#define TASK_SIZE 			0x600000000000
#define TASK_UNMAPPED_BASE 	0x2ff000000000
#define STACK_TOP 			0x400000000000
#define STACK_TOP_MAX 		STACK_TOP

#define KERNEL_UNMAPPED_BASE 	0x680000000000UL
#define VMALLOC_START 		0x680000000000UL
#define PKMAP_BASE 			(((VMALLOC_START - 2 * PAGE_SIZE) - LAST_PKMAP * PAGE_SIZE) & PMD_MASK)
#define VMALLOC_END			0x700000000000UL
#define MODULES_VADDR		VMALLOC_START
#define MODULES_END			VMALLOC_END
#define MODULES_LEN			(MODULES_VADDR - MODULES_END)

#ifndef __ASSEMBLY__
void start_thread(struct pt_regs *regs, unsigned long new_ip,
		  unsigned long new_sp);

/* Application entries save a task-owned frame. Kernel threads may have no
 * user frame; do not report a fabricated zero PC for a live user syscall.
 */
static inline unsigned long gflux_saved_ip(const struct pt_regs *regs)
{
	return regs ? regs->ip : 0;
}

static inline unsigned long gflux_saved_sp(const struct pt_regs *regs)
{
	return regs ? regs->sp : 0;
}

#define KSTK_EIP(tsk) gflux_saved_ip(READ_ONCE(task_pt_regs(tsk)))
#define KSTK_ESP(tsk) gflux_saved_sp(READ_ONCE(task_pt_regs(tsk)))

#endif /* !__ASSEMBLY__ */

#endif
