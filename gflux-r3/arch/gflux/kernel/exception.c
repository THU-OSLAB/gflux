// SPDX-License-Identifier: GPL-2.0
/* r0 places both the snapshot and xstate storage on this Linux task's stack.
 * The stack and current->thread.regs remain owned by the task across sleep.
 */
#include <linux/entry-common.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/task_stack.h>

#include <asm/exception.h>
#include <asm/mm_probe.h>
#include <asm/r0_call.h>
#include <asm/return.h>
#include <asm/entry.h>
#include <asm/xol.h>
#include <asm/fpu.h>
#include <asm/syscall.h>

#include <uapi/gflux/boot.h>
#include <uapi/gflux/context.h>
#include <uapi/gflux/mpk.h>
#include <uapi/gflux/ops.h>

/* Direct r0 exception delivery into Linux MM, exception tables and signals.
 * The mmap-lock retry/completion protocol follows arch/x86/mm/fault.c in this
 * Linux tree; no host alias repair or signal-restorer retry is involved.
 */
#include <linux/mm.h>
#include <linux/hugetlb.h>
#include <linux/pkeys.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>

#include <asm/extable.h>
#include <asm/fault_stats.h>
#include <asm/ioport.h>
#include <asm/mmu.h>
#include <asm/ptrace.h>
#include <asm/aspace.h>
#include <asm/rewrite.h>
#include <asm/ptpool.h>
#include <asm/sections.h>

#ifdef CONFIG_GFLUX_MPK
/* Only the permanent, writable, key-zero direct map is eligible. Its shared
 * tables are immutable while a registered root is live; user leaves and
 * temporary aliases never qualify. Validate every table before reading it.
 */
static bool gflux_kernel_data_accessible(unsigned long root, unsigned long address)
{
	unsigned long table = root, physical = __pa(address);
	unsigned int shift;

	if (address < (unsigned long)__va(memory_start) ||
	    address >= (unsigned long)__va(memory_end))
		return false;
	for (shift = PGDIR_SHIFT; ; shift -= 9) {
		unsigned long entry, required = _PAGE_PRESENT | _PAGE_RW | _PAGE_USER;
		unsigned long mask = (1UL << shift) - 1;

		if (!PAGE_ALIGNED(table) || !gflux_pt_frame(table))
			return false;
		entry = READ_ONCE(((unsigned long *)__va(table))[(address >> shift) & 511]);
		if ((entry & required) != required)
			return false;
		if (shift == PAGE_SHIFT ||
		    ((shift == PUD_SHIFT || shift == PMD_SHIFT) && (entry & _PAGE_PSE)))
			return !(entry & _PAGE_PKEY_MASK) && (entry & _PAGE_NX) &&
			       ((entry & GFLUX_PFN_MASK & ~mask) | (address & mask)) == physical;
		table = entry & GFLUX_PFN_MASK;
	}
}

static bool gflux_retry_kernel_pkey_fault(const struct pt_regs *regs,
					 const struct gflux_exception *exception,
					 unsigned int pkru)
{
	unsigned long root, stack = (unsigned long)task_stack_page(current);
	unsigned long expected = GFLUX_PF_PRESENT | GFLUX_PF_USER | GFLUX_PF_PKEY;
	long registered;

	if (user_mode(regs) || pkru != GFLUX_MPK_KERNEL_PKRU ||
	    exception->vector != GFLUX_TRAP_PF ||
	    (exception->error & ~GFLUX_PF_WRITE) != expected ||
	    regs->ip < (unsigned long)_stext || regs->ip >= (unsigned long)_etext ||
	    regs->sp < stack || regs->sp >= task_stack_top(current) ||
	    current->thread.kernel_pkey_retry || !current->active_mm)
		return false;

	root = gflux_aspace_root();
	registered = gflux_r0_syscall1(GFLUX_R0_SYSCALL_MM_ROOT,
				     current->active_mm->context.aspace_handle);
	if (registered <= 0 || root != (unsigned long)registered ||
	    !gflux_kernel_data_accessible(root, exception->address))
		return false;

	/* R0 captured kernel PKRU zero and reasserted that same value on entry.
	 * Real hardware faults have been observed despite fully allowed memory;
	 * reasserting zero alone restored execution in an isolated control. The
	 * platform cause is unresolved. Preserve the instruction and permissions,
	 * and bound recovery to one fault in this task's kernel continuation.
	 * A second fault follows the ordinary fatal path, even after migration.
	 */
	current->thread.kernel_pkey_retry = true;
	pr_warn_ratelimited("gflux recovered inconsistent kernel PKU fault: comm=%s pid=%d\n",
			    current->comm, task_pid_nr(current));
	return true;
}
#else
static bool gflux_retry_kernel_pkey_fault(const struct pt_regs *regs,
					 const struct gflux_exception *exception,
					 unsigned int pkru)
{
	return false;
}
#endif

static void gflux_record_exception(const struct gflux_exception *exception)
{
	current->thread.trap_nr = exception->vector;
	current->thread.error_code = exception->error;
	if (exception->vector == GFLUX_TRAP_PF)
		current->thread.cr2 = exception->address;
}

/* Same priority/mask rules as arch/x86/kernel/fpu/core.c. The direct entry
 * saved the interrupted application xstate before any Linux code ran.
 */
#define GFLUX_FP_INVALID 0x001
#define GFLUX_FP_DIVZERO 0x004
#define GFLUX_FP_OVERFLOW 0x008
#define GFLUX_FP_DENORMAL_UNDERFLOW 0x012
#define GFLUX_FP_PRECISION 0x020
#define GFLUX_MXCSR_MASK_SHIFT 7

static int gflux_math_exception_code(unsigned long vector)
{
	const struct xregs_state *xstate = task_xstate(current);
	const struct fxregs_state *state = &xstate->i387;
	unsigned int error = vector == GFLUX_TRAP_MF ? state->swd & ~state->cwd :
		state->mxcsr & ~(state->mxcsr >> GFLUX_MXCSR_MASK_SHIFT);

	if (error & GFLUX_FP_INVALID) return FPE_FLTINV;
	if (error & GFLUX_FP_DIVZERO) return FPE_FLTDIV;
	if (error & GFLUX_FP_OVERFLOW) return FPE_FLTOVF;
	if (error & GFLUX_FP_DENORMAL_UNDERFLOW) return FPE_FLTUND;
	if (error & GFLUX_FP_PRECISION) return FPE_FLTRES;
	return 0;
}

static void gflux_fault_signal(struct pt_regs *regs,
			       const struct gflux_exception *exception,
			       int signal, int code)
{
	if (user_mode(regs)) {
		if (show_unhandled_signals && unhandled_signal(current, signal) && printk_ratelimit()) {
			pr_warn("gflux unhandled user signal: comm=%s pid=%d signal=%d vector=%llu ip=%llx address=%llx error=%llx",
				current->comm, task_pid_nr(current), signal, exception->vector,
				regs->ip, exception->address, exception->error);
			print_vma_addr(KERN_CONT " in ", regs->ip);
			pr_cont("\n");
		}
		gflux_record_exception(exception);
		force_sig_fault(signal, code, (void __user *)exception->address);
		return;
	}
	if (fixup_exception(regs, exception->vector, exception->error,
			    exception->address))
		return;
	show_regs(regs);
	panic("unhandled gFlux kernel exception %llu: ip=%lx address=%llx error=%llx",
	      exception->vector, (unsigned long)regs->ip, exception->address,
	      exception->error);
}

static bool gflux_vma_access_error(unsigned long error,
				   const struct vm_area_struct *vma)
{
	return gflux_fault_access_error(error, vma->vm_flags & VM_READ,
					vma->vm_flags & VM_WRITE, vma->vm_flags & VM_EXEC);
}

static __always_inline vm_fault_t resolve_fault(struct vm_area_struct *vma, unsigned long address,
		unsigned int flags, struct pt_regs *regs, unsigned long error)
{
	u64 stamp = gflux_mm_probe_cow_selected(user_mode(regs), error) ?
		gflux_mm_probe_parent_begin() : 0;
	vm_fault_t fault = handle_mm_fault(vma, address, flags, regs);

	gflux_mm_probe_end(GFLUX_MM_PARENT_WP_RESOLVE, stamp);
	return fault;
}

static void gflux_page_fault(struct pt_regs *regs,
			     const struct gflux_exception *exception)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long address = exception->address;
	unsigned long error = exception->error;
	unsigned int flags = FAULT_FLAG_DEFAULT;
	vm_fault_t fault;

	if (error & GFLUX_PF_RESERVED)
		panic("reserved-bit violation in gFlux page table at %lx", address);
	if (faulthandler_disabled() || (!user_mode(regs) && irqs_disabled()) ||
	    !mm || !gflux_user_alias_addr_valid(address)) {
		gflux_fault_note(GFLUX_FAULT_ATOMIC_GUARD);
		gflux_fault_signal(regs, exception, SIGSEGV, SEGV_MAPERR);
		return;
	}
	if (user_mode(regs)) {
		flags |= FAULT_FLAG_USER;
	}
	if (error & GFLUX_PF_WRITE)
		flags |= FAULT_FLAG_WRITE;
	if (error & GFLUX_PF_INSTRUCTION)
		flags |= FAULT_FLAG_INSTRUCTION;

	/* Follow x86's per-VMA fast path. Resolver retries and gFlux admission
	 * decisions still fall back to mmap_lock before retrying or signaling.
	 */
	if (flags & FAULT_FLAG_USER) {
		vma = lock_vma_under_rcu(mm, address);
		if (vma) {
			if (gflux_vma_access_error(error, vma)) {
				/* Linux 6.12 can finish a stable permission rejection
				 * under the VMA read lock. Keep gFlux quarantine, PKU
				 * and executable-admission cases on the mmap-lock path.
				 */
				bool direct = !(error & (GFLUX_PF_PKEY | GFLUX_PF_INSTRUCTION)) &&
					!gflux_rewrite_conflicts(mm, vma->vm_start, vma->vm_end);

				vma_end_read(vma);
				if (direct) {
					gflux_fault_note(GFLUX_FAULT_VMA_DENIED);
					gflux_fault_signal(regs, exception, SIGSEGV, SEGV_ACCERR);
					return;
				}
			} else {
				fault = resolve_fault(vma, address, flags | FAULT_FLAG_VMA_LOCK, regs, error);
				if (!(fault & (VM_FAULT_RETRY | VM_FAULT_COMPLETED)))
					vma_end_read(vma);
				/* The VMA-only access hook can reject a transient rewrite
				 * overlap. Recheck under mmap_lock before signaling it.
				 */
				if (!(fault & (VM_FAULT_RETRY | VM_FAULT_SIGSEGV)))
					goto done;
				if (fault_signal_pending(fault, regs))
					return;
			}
		}
	}

retry:
	vma = lock_mm_and_find_vma(mm, address, regs);
	if (!vma) {
		gflux_fault_note(GFLUX_FAULT_VMA_MISSING);
		gflux_fault_signal(regs, exception, SIGSEGV, SEGV_MAPERR);
		return;
	}
	if (gflux_rewrite_conflicts(mm, vma->vm_start, vma->vm_end)) {
		/* Temporary RW protection can merge the code VMA with adjacent
		 * data. The address-less GUP/MM access hook conservatively rejects
		 * that whole VMA; a real fault must retry after the transaction,
		 * not turn an unrelated COW access into SIGSEGV. Never wait while
		 * holding mmap_lock: the publisher needs it to finish.
		 */
		mmap_read_unlock(mm);
		if (mutex_lock_killable(&mm->context.host_rewrite_mutex)) {
			if (!user_mode(regs))
				gflux_fault_signal(regs, exception, SIGBUS, BUS_ADRERR);
			return;
		}
		mutex_unlock(&mm->context.host_rewrite_mutex);
		/* Retry the instruction, not its stale hardware error bits (the
		 * publisher may have restored NX/PKRU permissions in the meantime).
		 */
		return;
	}
	if (gflux_vma_access_error(error, vma)) {
		u32 pkey = vma_pkey(vma);

		mmap_read_unlock(mm);
		gflux_fault_note(GFLUX_FAULT_VMA_DENIED);
		if (user_mode(regs) && (error & GFLUX_PF_PKEY)) {
			gflux_record_exception(exception);
			force_sig_pkuerr((void __user *)address, pkey);
			return;
		}
		gflux_fault_signal(regs, exception, SIGSEGV,
				   error & GFLUX_PF_PKEY ? SEGV_PKUERR : SEGV_ACCERR);
		return;
	}

	fault = resolve_fault(vma, address, flags, regs, error);
	/* RETRY and COMPLETED release mmap_lock inside the MM core. */
	if (fault_signal_pending(fault, regs)) {
		if (!user_mode(regs))
			gflux_fault_signal(regs, exception, SIGBUS, BUS_ADRERR);
		return;
	}
	if (fault & VM_FAULT_COMPLETED) {
		return;
	}
	if (fault & VM_FAULT_RETRY) {
		gflux_fault_note(GFLUX_FAULT_RESOLVER_RETRY);
		flags |= FAULT_FLAG_TRIED;
		goto retry;
	}
	mmap_read_unlock(mm);
done:
	if (!(fault & VM_FAULT_ERROR)) {
		return;
	}

	gflux_fault_note(GFLUX_FAULT_RESOLVER_ERROR);
	if (fault & VM_FAULT_OOM) {
		if (user_mode(regs))
			pagefault_out_of_memory();
		else
			gflux_fault_signal(regs, exception, SIGSEGV, SEGV_MAPERR);
	} else if (fault & (VM_FAULT_SIGBUS | VM_FAULT_HWPOISON | VM_FAULT_HWPOISON_LARGE)) {
		if (user_mode(regs) && (fault & (VM_FAULT_HWPOISON | VM_FAULT_HWPOISON_LARGE))) {
			unsigned int lsb = fault & VM_FAULT_HWPOISON ? PAGE_SHIFT :
				hstate_index_to_shift(VM_FAULT_GET_HINDEX(fault));

			gflux_record_exception(exception);
			force_sig_mceerr(BUS_MCEERR_AR, (void __user *)address, lsb);
			return;
		}
		gflux_fault_signal(regs, exception, SIGBUS,
				   fault & (VM_FAULT_HWPOISON | VM_FAULT_HWPOISON_LARGE) ?
				   BUS_MCEERR_AR : BUS_ADRERR);
	} else if (fault & VM_FAULT_SIGSEGV) {
		gflux_fault_signal(regs, exception, SIGSEGV, SEGV_MAPERR);
	} else {
		BUG();
	}
}

static __always_inline void gflux_dispatch_page_fault(struct pt_regs *regs,
					const struct gflux_exception *exception)
{
	u64 stamp = gflux_mm_probe_begin();

	gflux_page_fault(regs, exception);
	gflux_mm_probe_fault_end(stamp, user_mode(regs), exception->error);
}

static void gflux_handle_exception_slow(struct pt_regs *regs,
			    const struct gflux_exception *input)
{
	struct gflux_exception exception = *input;
	siginfo_t info = { };
	int signal, code;

	if (exception.vector == GFLUX_TRAP_SYSCALL) {
		if (!user_mode(regs))
			panic("R0 forwarded a kernel syscall as an application syscall");
		gflux_direct_syscall(regs);
	}

	switch (exception.vector) {
	case GFLUX_TRAP_DE: signal = SIGFPE; code = FPE_INTDIV; break;
	case GFLUX_TRAP_DB: signal = SIGTRAP; code = TRAP_TRACE; break;
	case GFLUX_TRAP_BP: signal = SIGTRAP; code = TRAP_BRKPT; break;
	case GFLUX_TRAP_OF:
	case GFLUX_TRAP_TS: signal = SIGSEGV; code = SI_KERNEL; break;
	case GFLUX_TRAP_NP:
	case GFLUX_TRAP_SS: signal = SIGBUS; code = SI_KERNEL; break;
	case GFLUX_TRAP_AC: signal = SIGBUS; code = BUS_ADRALN; break;
	case GFLUX_TRAP_MF:
	case GFLUX_TRAP_XM:
		signal = SIGFPE;
		code = gflux_math_exception_code(exception.vector);
		if (user_mode(regs) && !code)
			return;
		break;
	case GFLUX_TRAP_UD: signal = SIGILL; code = ILL_ILLOPN; break;
	case GFLUX_TRAP_GP: signal = SIGSEGV; code = SI_KERNEL; break;
	case GFLUX_TRAP_PF: signal = SIGSEGV; code = SEGV_MAPERR; break;
	default:
		panic("unsupported r0 exception vector %llu", exception.vector);
	}
	if (exception.vector == GFLUX_TRAP_PF && (exception.error & GFLUX_PF_RESERVED))
		panic("reserved-bit violation in r0 exception at %llx", exception.address);
	if (exception.vector != GFLUX_TRAP_PF)
		exception.address = code == SI_KERNEL || exception.vector == GFLUX_TRAP_AC ? 0 : regs->ip;
	info.si_signo = signal;
	info.si_code = code;
	info.si_addr = (void *)exception.address;
	/* Entry has already detached the CPU-owned frame. Enable delivery before
	 * a user fault's MM/XOL work can allocate or wait for another task.
	 */
	if (user_mode(regs) && !faulthandler_disabled())
		local_irq_enable();
#ifdef CONFIG_GFLUX_MPK
	if (user_mode(regs) && current->mm && !faulthandler_disabled()) {
		if (exception.vector == GFLUX_TRAP_UD && gflux_rewrite_exception(regs))
			return;
		if (exception.vector == GFLUX_TRAP_GP &&
		    gflux_io_exception(&signal, &info, regs, &exception))
			return;
		if (exception.vector == GFLUX_TRAP_PF &&
		    (exception.error & GFLUX_PF_INSTRUCTION))
			gflux_xol_finish_fault(regs, exception.error, exception.address);
		if (current->thread.xol && gflux_xol_exception(&signal, &info, regs, &exception))
			return;
	}
#endif
	if (exception.vector == GFLUX_TRAP_PF) {
		gflux_dispatch_page_fault(regs, &exception);
		return;
	}
	exception.address = (unsigned long)info.si_addr;
	gflux_fault_signal(regs, &exception, signal, info.si_code);
}

static __always_inline bool gflux_xol_idle(void)
{
#ifdef CONFIG_GFLUX_MPK
	return !current->thread.xol || !gflux_xol_pending();
#else
	return true;
#endif
}

void gflux_handle_exception(struct pt_regs *regs,
			    const struct gflux_exception *input)
{
	/* A data fault cannot start XOL. Pending slot execution still needs the
	 * full decoder to translate the interrupted context back to App state.
	 * Ordinary user faults need neither siginfo storage nor the vector switch.
	 */
	if (likely(input->vector == GFLUX_TRAP_PF) && user_mode(regs) &&
	    !(input->error & (GFLUX_PF_INSTRUCTION | GFLUX_PF_RESERVED)) &&
	    gflux_xol_idle()) {
		if (!faulthandler_disabled())
			local_irq_enable();
		gflux_dispatch_page_fault(regs, input);
		return;
	}
	gflux_handle_exception_slow(regs, input);
}

#ifdef CONFIG_GFLUX_SELFTEST
/* Production path observations already live in R0's per-CPU counters. */
static atomic64_t fault_sync_count = ATOMIC64_INIT(0);

u64 gflux_fault_count(void)
{
	return atomic64_read(&fault_sync_count);
}
#endif

void gflux_register_exceptions(void)
{
	struct tls_pcpu *cpu = this_cpu_ptr(&tls_pcpu);
	struct gflux_exception_registration config = {
		.version = GFLUX_CONTEXT_VERSION, .size = sizeof(config),
		.handler = (unsigned long)gflux_exception_entry,
		.stack_top_pointer = (unsigned long)&cpu->stack_top,
		.in_kernel_pointer = (unsigned long)&cpu->in_kernel,
		.stack_bytes = THREAD_SIZE, .top_gap = PAGE_SIZE,
		.user_regs_bytes = sizeof(struct pt_regs),
	};
	long result = gflux_r0_syscall2(GFLUX_R0_SYSCALL_EXCEPTION_REGISTER,
				      (unsigned long)&config,
				      IS_ENABLED(CONFIG_GFLUX_MPK));
	if (result)
		panic("guest exception registration failed: %ld", result);
}

static void context_to_regs(const struct gflux_context *context,
			    struct pt_regs *regs)
{
	/* Every word is assigned below; only UINTR metadata has no input word.
	 * Keep this assertion so adding a register cannot expose stale stack data.
	 */
	BUILD_BUG_ON(sizeof(*regs) != 20 * sizeof(u64));
	regs->uirrv = 0;
#define COPY_GPR(name, field) regs->field = context->gprs[GFLUX_GPR_##name]
	COPY_GPR(R15, r15); COPY_GPR(R14, r14); COPY_GPR(R13, r13); COPY_GPR(R12, r12);
	COPY_GPR(R11, r11); COPY_GPR(R10, r10); COPY_GPR(R9, r9); COPY_GPR(R8, r8);
	COPY_GPR(RDI, di); COPY_GPR(RSI, si); COPY_GPR(RBP, bp); COPY_GPR(RBX, bx);
	COPY_GPR(RDX, dx); COPY_GPR(RCX, cx); COPY_GPR(RAX, ax);
#undef COPY_GPR
	regs->ip = context->ip;
	regs->sp = context->sp;
	regs->flags = (context->flags & GFLUX_RETURN_RFLAGS_MASK) | GFLUX_REGS_R0_ENTRY;
	if (!(context->software_flags & GFLUX_CONTEXT_IRQ_ENABLED))
		regs->flags |= GFLUX_REGS_IRQ_DISABLED;
	regs->orig_ax = -1;
}

#ifdef CONFIG_GFLUX_MPK
extern const char __gflux_mpk_bad_pkru[];
#endif

DEFINE_PER_CPU(unsigned long, gflux_async_sequence);

asmlinkage __noreturn void gflux_exception_entry(struct gflux_context *context,
						    struct xregs_state *xstate)
{
	u64 stamp = gflux_mm_probe_parent_begin();
	bool trace_cow;
	struct pt_regs regs, *old_regs = current->thread.regs;
	struct gflux_exception exception = {
		.vector = context->vector, .address = context->address, .error = context->error,
	};
	bool from_user, restore_in_kernel, retry_pkey;
	bool irq_enabled = context->software_flags & GFLUX_CONTEXT_IRQ_ENABLED;
	unsigned long fsbase = context->fsbase;
	unsigned int pkru = context->pkru;
	irqentry_state_t irq_state;
	unsigned long sequence;
	unsigned long voluntary = current->nvcsw, involuntary = current->nivcsw;
	bool fast_candidate, lazy_user_xstate;
	struct xregs_state *saved_xstate;

	this_cpu_inc(gflux_async_sequence);
	sequence = this_cpu_read(gflux_async_sequence);

	/* Classify with integer state while software IRQs remain disabled, just
	 * like IRQ entry. No SIMD instructions are emitted by the C compiler.
	 */
#ifdef CONFIG_GFLUX_SELFTEST
	if (exception.vector == GFLUX_TRAP_PF)
		atomic64_inc(&fault_sync_count);
#endif
	wrfsbase(0);
	context_to_regs(context, &regs);
	from_user = gflux_entry_from_user(&regs, pkru,
		context->software_flags & GFLUX_CONTEXT_IN_KERNEL);
#ifdef CONFIG_GFLUX_MPK
	/* A single-stepped App CALL may land at the first byte of a syscall
	 * gate. No gate instruction has executed yet: consume its task-owned
	 * XOL completion (including the CALL return-address fixup) as App work,
	 * before the audited transition-PC rule treats it as a kernel tail.
	 * Only exact entry PCs and captured App PKRU qualify; a middle-of-gate
	 * exception never gains authority from an application-selected RIP.
	 */
	if (pkru == GFLUX_MPK_APP_PKRU && exception.vector == GFLUX_TRAP_DB &&
	    gflux_xol_pending() &&
	    (regs.ip == (unsigned long)gflux_syscall_fast ||
	     regs.ip == (unsigned long)gflux_syscall_rewrite_fast))
		from_user = true;
	/* A rejected domain-gate entry is an application fault, even if the
	 * attempt reached WRPKRU before failing its immediate value/GS check.
	 * Never resume that application with the temporary kernel PKRU.
	 */
	if (regs.ip == (unsigned long)__gflux_mpk_bad_pkru) {
		from_user = true;
		pkru = GFLUX_MPK_APP_PKRU;
	}
#endif
	regs.umode = from_user;
	retry_pkey = gflux_retry_kernel_pkey_fault(&regs, &exception, pkru);
	if (unlikely(!from_user && exception.vector == GFLUX_TRAP_PF &&
		     (exception.error & GFLUX_PF_PKEY) && !retry_pkey)) {
		unsigned long delivery_gs;

		asm volatile("rdgsbase %0" : "=r"(delivery_gs));
		pr_emerg("gflux kernel PKU fault: cpu=%u comm=%s pid=%d saved_pkru=%x saved_fs=%lx software_flags=%llx delivery_gs=%lx\n",
			 raw_smp_processor_id(), current->comm, task_pid_nr(current),
			 pkru, fsbase, context->software_flags, delivery_gs);
	}
	fast_candidate = from_user && exception.vector == GFLUX_TRAP_PF &&
		(context->software_flags & GFLUX_CONTEXT_LOCAL_PF_RF_SAFE) &&
		!(exception.error & (GFLUX_PF_INSTRUCTION | GFLUX_PF_PKEY | GFLUX_PF_RESERVED)) &&
		!(regs.flags & X86_EFLAGS_TF) && !current->ptrace &&
		gflux_xol_idle() &&
		!test_thread_flag(TIF_NEED_FPU_LOAD);
	lazy_user_xstate = fast_candidate && !(exception.error & GFLUX_PF_PRESENT);
	/* Ordinary MM work is compiled without FP instructions. Keep the live
	 * user registers for a non-present data fault; switch_to, kernel_fpu_begin,
	 * signal delivery and fork materialize them before another owner can use
	 * the hardware. Other entries retain the eager task/frame snapshot.
	 */
	if (!lazy_user_xstate) {
		saved_xstate = from_user ? task_xstate(current) : xstate;
		memset(&saved_xstate->header, 0, sizeof(saved_xstate->header));
		save_xstate_full(saved_xstate);
	}
	restore_in_kernel = !from_user && !(context->software_flags & GFLUX_CONTEXT_IN_KERNEL);
	if (restore_in_kernel)
		this_cpu_write(tls_pcpu.in_kernel, true);
	if (from_user) {
		if (!lazy_user_xstate)
			set_thread_flag(TIF_NEED_FPU_LOAD);
		current->thread.fsbase = fsbase;
	}
	current->thread.regs = &regs;
	irq_state = irqentry_enter(&regs);
	if (!from_user && irq_enabled)
		local_irq_enable();
	trace_cow = exception.vector == GFLUX_TRAP_PF &&
		gflux_mm_probe_cow_selected(from_user, exception.error);
	gflux_mm_probe_end(GFLUX_MM_PARENT_WP_ENTRY, trace_cow ? stamp : 0);
	if (!retry_pkey)
		gflux_handle_exception(&regs, &exception);
	stamp = trace_cow ? gflux_mm_probe_parent_begin() : 0;
	local_irq_disable();
	irqentry_exit(&regs, irq_state);
	current->thread.regs = old_regs;
	if (from_user) {
		fsbase = current->thread.fsbase;
	} else {
		if (restore_in_kernel)
			this_cpu_write(tls_pcpu.in_kernel, false);
		BUG_ON(restore_xstate(xstate));
	}
	gflux_mm_probe_end(GFLUX_MM_PARENT_WP_EXIT, stamp);
	if (fast_candidate && !(regs.flags & GFLUX_REGS_EXIT_WORK) &&
	    sequence == this_cpu_read(gflux_async_sequence) && voluntary == current->nvcsw &&
	    involuntary == current->nivcsw) {
#ifdef CONFIG_GFLUX_SELFTEST
		struct pt_regs original;

		context_to_regs(context, &original);
		original.umode = true;
		BUG_ON(memcmp(&original, &regs, sizeof(regs)) || fsbase != context->fsbase);
		pr_info_once("gflux PF local return passed: unchanged_regs=1 rf_policy=1 task_owned=1\n");
#endif
		/* RF only suppresses instruction breakpoints. R0 certified none can
		 * become active under this CPU policy; TF/XOL/ptrace and changed
		 * contexts were excluded. Do not alter the original entry snapshot.
		 * The existing committed local return still owns notification races.
		 */
		regs.flags &= ~X86_EFLAGS_RF;
	}
	if (trace_cow)
		gflux_mm_probe_return_arm(&regs);
	gflux_return_regs(&regs, fsbase, pkru, from_user || irq_enabled);
}
