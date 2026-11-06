// SPDX-License-Identifier: GPL-2.0
/* Shared and writable executable mappings use task-owned instruction slots. */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include <asm/insn.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/signal.h>
#include <asm/xol.h>
#include <asm/ioport.h>
#include <asm/rewrite.h>
#include <asm/processor-flags.h>
#include <asm/exception.h>

/* Definitions belong to the same in-tree x86 source as the generated core. */
#include <asm/uprobes.h>
#include <asm/gflux-xol-api.h>

struct gflux_xol_state {
	struct arch_uprobe_task autask;
	unsigned long vaddr;
	unsigned long xol_vaddr;
	struct page *slot_page;
	struct work_struct free_work;
	struct arch_uprobe auprobe;
	bool pending;
	bool syscall;
};

/* gFlux implements the 64-bit application ABI. */
static bool is_64bit_mm(struct mm_struct *mm) { return true; }
static bool user_64bit_mode(struct pt_regs *regs) { return true; }

/* Intel SDM Vol. 1, 18.3.1: 3e is NOTRACK on near indirect CALL/JMP.
 * Linux 6.6 uprobes conservatively rejects all DS prefixes. Admit only this
 * 64-bit form, without any other legacy prefix (in particular FS/GS/LOCK).
 * Keep the byte in the copied instruction: relocation, CALL return fixup,
 * the MPK byte scan and hardware branch semantics remain unchanged.
 */
static bool gflux_xol_notrack(const struct insn *insn)
{
	unsigned int operation = X86_MODRM_REG(insn->modrm.value);

	return !insn->vex_prefix.nbytes && insn->prefixes.nbytes == 1 && insn->prefixes.bytes[0] == 0x3e &&
	       insn->opcode.nbytes == 1 && insn->opcode.bytes[0] == 0xff &&
	       (operation == 2 || operation == 4);
}

static bool gflux_xol_locked_rmw(const struct insn *insn)
{
	unsigned int i, seen = 0, bit, extension = X86_MODRM_REG(insn->modrm.value);
	u8 opcode;

	/* Intel SDM LOCK list. Execute the complete memory RMW in hardware,
	 * with App PKRU and normal TF handling. Never emulate its atomicity.
	 * Reject register operands, duplicate prefix groups and other opcodes.
	 */
	if (!insn->opcode.nbytes || insn->vex_prefix.nbytes || !insn->modrm.nbytes ||
	    X86_MODRM_MOD(insn->modrm.value) == 3)
		return false;
	opcode = insn->opcode.bytes[insn->opcode.nbytes - 1];
	for (i = 0; i < insn->prefixes.nbytes; i++) {
		switch (insn->kaddr[i]) {
		case 0xf0: bit = 1; break;
		case 0x66: bit = 2; break;
		case 0x67: bit = 4; break;
		case 0x64: case 0x65: bit = 8; break;
		default: return false;
		}
		if (seen & bit) return false;
		seen |= bit;
	}
	if (!(seen & 1)) return false;
	if (insn->opcode.nbytes == 1) {
		/* ADD/OR/ADC/SBB/AND/SUB/XOR with memory destination. */
		if (opcode <= 0x31 && (opcode & 7) <= 1) return true;
		switch (opcode) {
		case 0x80: case 0x81: case 0x83: return extension < 7; /* not CMP */
		case 0x86: case 0x87: return true; /* XCHG */
		case 0xf6: case 0xf7: return extension == 2 || extension == 3; /* NOT/NEG */
		case 0xfe: case 0xff: return extension <= 1; /* INC/DEC */
		default: return false;
		}
	}
	if (insn->opcode.nbytes != 2 || insn->opcode.bytes[0] != 0x0f) return false;
	switch (opcode) {
	case 0xab: case 0xb3: case 0xbb: /* BTS/BTR/BTC */
	case 0xb0: case 0xb1: /* CMPXCHG */
	case 0xc0: case 0xc1: return true; /* XADD */
	case 0xba: return extension >= 5; /* not BT */
	case 0xc7: return extension == 1; /* CMPXCHG8B/16B, not xstate */
	default: return false;
	}
}

/* Compiler alignment padding: 0f 1f /0 is a true multi-byte NOP, not a
 * memory access (Intel SDM Vol. 2B, NOP). Allow only its 66/CS prefixes;
 * retain hardware execution and normal XOL TF/RIP fixups, including when
 * the apparent memory operand is non-canonical. LOCK remains rejected.
 */
static bool gflux_xol_prefixed_nop(const struct insn *insn)
{
	unsigned int i;

	if (insn->rex_prefix.nbytes || insn->vex_prefix.nbytes ||
	    insn->opcode.nbytes != 2 || insn->opcode.bytes[0] != 0x0f ||
	    insn->opcode.bytes[1] != 0x1f || !insn->modrm.nbytes ||
	    X86_MODRM_REG(insn->modrm.value) != 0)
		return false;
	for (i = 0; i < insn->prefixes.nbytes; i++)
		if (insn->kaddr[i] != 0x66 && insn->kaddr[i] != 0x2e)
			return false;
	return true;
}

/* Intel SDM Vol. 1 sections 10.5 and 13.7-13.10. These memory forms only
 * access user FP/SIMD state. R0 keeps XCR0[9] clear on every worker, so even
 * XRSTOR with EDX:EAX requesting PKRU cannot change that domain register.
 * Match the existing executable-byte admission policy, not the old blanket
 * denial of group 0f ae/c7. Supervisor XSAVES/XRSTORS and prefixed forms
 * remain rejected. The actual memory access still executes with App PKRU.
 */
static bool gflux_xol_fp_memory(const struct insn *insn)
{
	unsigned int operation = X86_MODRM_REG(insn->modrm.value);

	if (insn->prefixes.nbytes || insn->vex_prefix.nbytes ||
	    insn->opcode.nbytes != 2 || insn->opcode.bytes[0] != 0x0f ||
	    !insn->modrm.nbytes || X86_MODRM_MOD(insn->modrm.value) == 3)
		return false;
	/* FXSAVE, FXRSTOR, LDMXCSR, STMXCSR, XSAVE, XRSTOR, XSAVEOPT. */
	if (insn->opcode.bytes[1] == 0xae)
		return operation <= 6;
	return insn->opcode.bytes[1] == 0xc7 && operation == 4; /* XSAVEC */
}

#include "xol-core.inc"

bool gflux_xol_pending(void)
{
	return current->thread.xol && current->thread.xol->pending;
}

static void gflux_xol_abort(struct gflux_xol_state *state, struct pt_regs *regs)
{
	if (state->auprobe.ops->abort)
		state->auprobe.ops->abort(&state->auprobe, regs);
	regs->ip = state->vaddr;
	if (!state->autask.saved_tf)
		regs->flags &= ~X86_EFLAGS_TF;
	state->pending = false;
}

/* Return true when the application's own TF requests a visible debug trap. */
static bool gflux_xol_post(struct gflux_xol_state *state, struct pt_regs *regs)
{
	bool trace = state->autask.saved_tf;
	int ret = 0;

	pagefault_disable();
	if (state->auprobe.ops->post_xol)
		ret = state->auprobe.ops->post_xol(&state->auprobe, regs);
	pagefault_enable();
	if (ret) {
		regs->ip = state->vaddr;
		trace = false;
	}
	if (!state->autask.saved_tf)
		regs->flags &= ~X86_EFLAGS_TF;
	state->pending = false;
	return trace;
}

/* Only exceptional executable VMAs reach the instruction decoder. */
static bool gflux_xol_vma(struct mm_struct *mm, unsigned long address)
{
	struct vm_area_struct *vma = find_vma(mm, address);

	return vma && address >= vma->vm_start && (vma->vm_flags & VM_EXEC) &&
	       (gflux_xol_required(vma->vm_flags) || gflux_user_pte_xol(mm, address));
}

static bool gflux_xol_fetch(struct mm_struct *mm, unsigned long ip,
			    unsigned long fault_address)
{
	/* CR2 may name the next page, not the instruction's first byte. A
	 * certified RX first page can border a refaulted/writable XOL page.
	 * Route that whole instruction through validation without changing
	 * either page's NX policy. An unrelated address is not provenance.
	 */
	return gflux_xol_vma(mm, ip) ||
		(fault_address >= ip && fault_address - ip < MAX_INSN_SIZE &&
		 gflux_xol_vma(mm, fault_address));
}

static void gflux_xol_memory_fault(struct gflux_exception *exception, siginfo_t *si,
				  unsigned long address, bool write)
{
	exception->address = address;
	exception->error = GFLUX_PF_USER | (write ? GFLUX_PF_WRITE : GFLUX_PF_INSTRUCTION);
	exception->vector = GFLUX_TRAP_PF;
	si->si_signo = SIGSEGV;
	si->si_code = SEGV_ACCERR;
	si->si_addr = (void *)address;
}

static bool gflux_xol_instruction_allowed(const struct insn *insn)
{
	if (gflux_xol_fp_memory(insn) || gflux_xol_locked_rmw(insn))
		return true;
	/* The existing MPK/GS/UINTR state remains owned by gFlux entry code. */
	if (insn->opcode.nbytes == 2 && insn->opcode.bytes[0] == 0x0f) {
		u8 opcode = insn->opcode.bytes[1];
		u8 modrm = insn->modrm.bytes[0];

		if (opcode == 0x01 || opcode == 0xc7 ||
		    (opcode == 0xae &&
		     ((modrm & 0xc0) != 0xc0 || insn->prefixes.nbytes)))
			return false;
	}
	return true;
}

/* Publish only a fully checked instruction. The old executable alias must
 * be revoked (including its TLB entries) before modifying the NX direct-map
 * backing. Never map a W+X kernel page or expose a partially copied gadget.
 */
static int gflux_xol_publish(struct gflux_xol_state *state, unsigned int length)
{
	u8 bytes[MAX_UINSN_BYTES];
	void *slot;

	if (!length || length > MAX_INSN_SIZE)
		return -EINVAL;
	memset(bytes, 0xcc, sizeof(bytes));
	memcpy(bytes, state->auprobe.ixol, length);
	if (!gflux_exec_bytes_safe(bytes, sizeof(bytes)))
		return -ENOEXEC;
	if (state->xol_vaddr) {
		vunmap((void *)state->xol_vaddr);
		state->xol_vaddr = 0;
	}
	memcpy(page_address(state->slot_page), bytes, sizeof(bytes));
	slot = vmap(&state->slot_page, 1, VM_MAP,
		    __pgprot(pgprot_val(PAGE_KERNEL_EXEC) & ~_PAGE_RW));
	if (!slot)
		return -ENOMEM;
	state->xol_vaddr = (unsigned long)slot;
	return 0;
}

/* Work on the task-owned register image supplied by direct exception entry.
 * The r0 exception-return ABI must commit TF and IP atomically; an ordinary
 * JMP-based return would single-step the return trampoline itself.
 */
bool gflux_xol_exception(int *sig, siginfo_t *si, struct pt_regs *interrupted,
			 struct gflux_exception *exception)
{
	struct gflux_xol_state *state = current->thread.xol;
	struct pt_regs regs;
	struct insn insn;
	unsigned long remaining, available, limit;
	const char *rejection = "decode";
	int ret;

	if (state && state->pending) {
		regs = *interrupted;
		if (*sig == SIGTRAP && si->si_code == TRAP_TRACE) {
			bool trace = gflux_xol_post(state, &regs);

			*interrupted = regs;
			if (trace)
				si->si_addr = (void *)regs.ip;
			return !trace;
		}
		/* A signal may precede the slot instruction or follow completion. */
		if (regs.ip == state->xol_vaddr)
			gflux_xol_abort(state, &regs);
		else
			gflux_xol_post(state, &regs);
		*interrupted = regs;
		if (*sig == SIGILL || *sig == SIGFPE || *sig == SIGTRAP)
			si->si_addr = (void *)regs.ip;
		return false;
	}
	if (exception->vector != GFLUX_TRAP_PF || *sig != SIGSEGV ||
	    !(exception->error & GFLUX_PF_INSTRUCTION) ||
	    !current->mm || !state)
		return false;
	if (!mmap_read_trylock(current->mm))
		return false;
	if (!gflux_xol_fetch(current->mm, interrupted->ip, exception->address)) {
		mmap_read_unlock(current->mm);
		return false;
	}
	mmap_read_unlock(current->mm);

	state->syscall = false;
	memset(&state->auprobe, 0, sizeof(state->auprobe));
	pagefault_disable();
	remaining = copy_from_user(state->auprobe.insn, (void __user *)interrupted->ip,
				   MAX_UINSN_BYTES);
	pagefault_enable();
	available = MAX_UINSN_BYTES - remaining;
	if (!available)
		return false;
	ret = insn_decode(&insn, state->auprobe.insn, available, INSN_MODE_64);
	if (ret) {
		if (remaining) {
			gflux_xol_memory_fault(exception, si, interrupted->ip + available, false);
			return false;
		}
		goto illegal;
	}
	/* A readable neighbor is not necessarily executable. */
	if (!mmap_read_trylock(current->mm))
		return false;
	for (limit = interrupted->ip; limit < interrupted->ip + insn.length;) {
		struct vm_area_struct *vma = find_vma(current->mm, limit);

		if (!vma || limit < vma->vm_start || !(vma->vm_flags & VM_EXEC)) {
			mmap_read_unlock(current->mm);
			gflux_xol_memory_fault(exception, si, limit, false);
			return false;
		}
		limit = vma->vm_end;
	}
	mmap_read_unlock(current->mm);
	regs = *interrupted;
	state->vaddr = regs.ip;
	if (insn.length == 2 && insn.opcode.nbytes == 2 &&
	    insn.opcode.bytes[0] == 0x0f && insn.opcode.bytes[1] == 0x05) {
		state->syscall = true;
		return false;
	}
	if (!insn.vex_prefix.nbytes && insn.opcode.nbytes == 1 && insn.opcode.bytes[0] == 0x9c) {
		unsigned long flags = regs.eflags & ~(X86_EFLAGS_VM | X86_EFLAGS_RF);
		unsigned int bytes = insn.opnd_bytes == 2 ? 2 : 8;

		pagefault_disable();
		remaining = copy_to_user((void __user *)(regs.sp - bytes),
					 &flags, bytes);
		pagefault_enable();
		if (remaining) {
			gflux_xol_memory_fault(exception, si, regs.sp - remaining, true);
			return false;
		}
		regs.sp -= bytes;
		regs.ip += insn.length;
		*interrupted = regs;
		return true;
	}
	if (gflux_io_is_insn(&insn))
		return gflux_io_handle(sig, si, interrupted, exception, &insn);
	rejection = "instruction-policy";
	if (!gflux_xol_instruction_allowed(&insn))
		goto illegal;
	rejection = "uprobe-analysis";
	ret = gflux_xol_analyze_insn(&state->auprobe, current->mm, regs.ip);
	if (ret)
		goto illegal;
	pagefault_disable();
	ret = state->auprobe.ops->emulate &&
	      state->auprobe.ops->emulate(&state->auprobe, &regs);
	pagefault_enable();
	if (ret) {
		*interrupted = regs;
		return true;
	}
	rejection = "publish";
	ret = gflux_xol_publish(state, insn.length);
	if (ret)
		goto illegal;
	if (state->auprobe.ops->pre_xol) {
		rejection = "pre-xol";
		ret = state->auprobe.ops->pre_xol(&state->auprobe, &regs);
		if (ret)
			goto illegal;
	}
	state->autask.saved_tf = !!(regs.flags & X86_EFLAGS_TF);
	regs.flags |= X86_EFLAGS_TF;
	regs.ip = state->xol_vaddr;
	state->pending = true;
	*interrupted = regs;
	return true;

illegal:
	if (show_unhandled_signals && unhandled_signal(current, SIGILL) && printk_ratelimit())
		pr_warn("gflux XOL rejection: comm=%s pid=%d ip=%llx stage=%s\n",
			current->comm, task_pid_nr(current), interrupted->ip, rejection);
	*sig = SIGILL;
	si->si_signo = SIGILL;
	si->si_code = ILL_ILLOPN;
	si->si_addr = (void *)interrupted->ip;
	exception->vector = GFLUX_TRAP_UD;
	return false;
}

/* Sleepable Linux exception context, after detaching the CPU-owned entry. */
void gflux_xol_finish_fault(struct pt_regs *regs,
			   unsigned long error, unsigned long fault_address)
{
	struct gflux_xol_state *state = current->thread.xol;
	bool required;

	if (!(error & GFLUX_PF_INSTRUCTION))
		return;
	mmap_read_lock(current->mm);
	required = gflux_xol_fetch(current->mm, regs->ip, fault_address);
	mmap_read_unlock(current->mm);
	if (!required)
		return;
	if (!state) {
		state = kzalloc(sizeof(*state), GFP_KERNEL);
		if (!state)
			goto nomem;
		state->slot_page = alloc_page(GFP_KERNEL);
		if (!state->slot_page) {
			kfree(state);
			goto nomem;
		}
		memset(page_address(state->slot_page), 0xcc, PAGE_SIZE);
		current->thread.xol = state;
	}
	if (state->syscall && state->vaddr == regs->ip) {
		state->syscall = false;
		gflux_direct_syscall(regs);
	}
	/* TF is committed only by the direct exception decoder and r0 return. */
	return;
nomem:
	force_sig(SIGSEGV);
}

void gflux_xol_interrupt(struct pt_regs *regs)
{
	struct gflux_xol_state *state = current->thread.xol;

	if (!state || !state->pending)
		return;
	if (regs->ip == state->xol_vaddr)
		gflux_xol_abort(state, regs);
	else if (gflux_xol_post(state, regs))
		force_sig_fault(SIGTRAP, TRAP_TRACE, (void __user *)regs->ip);
}

static void gflux_xol_free_work(struct work_struct *work)
{
	struct gflux_xol_state *state = container_of(work, struct gflux_xol_state, free_work);

	if (state->xol_vaddr)
		vunmap((void *)state->xol_vaddr);
	__free_page(state->slot_page);
	kfree(state);
}

void gflux_xol_release(struct task_struct *task)
{
	struct gflux_xol_state *state = task->thread.xol;

	task->thread.xol = NULL;
	if (!state)
		return;
	/* release_thread can run from an RCU softirq. Revoking the executable
	 * alias and waiting for its TLB invalidation must run in task context.
	 */
	INIT_WORK(&state->free_work, gflux_xol_free_work);
	schedule_work(&state->free_work);
}
