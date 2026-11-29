// SPDX-License-Identifier: GPL-2.0
/* Architecture-neutral VMA, MM fault and alias completion policy. */
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/signal.h>
#include <asm/current.h>
#include <asm/fault.h>
#include <asm/fault_stats.h>
#include <asm/mmu.h>
#include <asm/smp.h>

bool flux_resolve_user_fault(int *sigp, siginfo_t *si,
			     const struct flux_fault_context *context)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long addr = context->address;
	unsigned int flags = context->flags;
	vm_fault_t fault;
	bool mmap_lock_held = false;
	bool vma_lock_held = false;
	bool alias_complete = true;
	bool entered_in_kernel = context->in_kernel;
	bool deferred = context->deferred;
	bool was_in_kernel = !deferred && entered_in_kernel;
	bool interrupted_in_atomic = context->interrupted_in_atomic;
	bool on_user_return_path = context->on_user_return;
	bool entry_frame_fault = context->entry_frame;
	bool new_anon_fault, pte_was_present, uffd_wp_fault;

	/*
	 * Only user-address faults are handled here (from application code AND
	 * from flux-kernel uaccess like copy_to_user into skas memory). Faults
	 * on kernel addresses fall through to the uaccess exception fixup.
	 */
	if (!flux_user_alias_addr_valid(addr))
		return false;

	/*
	 * A host SIGSEGV can recur while an outer handler is resolving a Flux
	 * fault because SIGSEGV/SIGBUS use SA_NODEFER.  Do not recursively enter
	 * handle_mm_fault() when the Flux PTE already exists: this case only means
	 * that the active host mm is missing its alias (typically after fork/COW).
	 * Recursing through the full VM fault path can self-deadlock on folio and
	 * runqueue locks held by the outer handler.
	 */
	pte_was_present = flux_user_pte_present(mm, addr);
	uffd_wp_fault = (flags & FAULT_FLAG_WRITE) &&
		flux_user_pte_uffd_wp(mm, addr);
	/*
	 * The raw host error is synthesized by the signal path and its protection bit
	 * is not reliable enough to distinguish an absent host alias from a real
	 * write-protection/COW fault.  si_code is the host VM's authoritative
	 * classification: only SEGV_MAPERR means that the active host mm lacks the
	 * alias.  SEGV_ACCERR must take the normal handle_mm_fault() path so the
	 * Flux PTE can be made writable/COW instead of repeatedly reinstalling the
	 * same read-only alias.
	 */
	/*
	 * Match normal Linux uaccess semantics: a kernel access made while an
	 * atomic/scheduler lock was held in the interrupted context must not enter
	 * the sleeping MM path.  Use the entry snapshot rather than live
	 * in_atomic(): flux_signal_handler() adds its own migration pin before it
	 * calls this resolver, and that pin must not classify every app fault atomic.
	 * The host-alias repair ioctl takes a mutex and the host mmap lock, so calling
	 * it here can recurse through schedule_tail()/rseq with the rq lock held
	 * and corrupt the interrupted stack.  Fall through to the exception-table
	 * fixup; a later sleepable/user fault will install the missing alias.
	 *
	 * A hardware UINTR frame-store fault in interrupted application state is
	 * different: it happens before common UINTR entry and returning through
	 * rt_sigreturn would restore UIF and retry the same stores forever.  Let
	 * only that exact application-frame fault reach the synchronous MM path;
	 * kernel, syscall-return and ordinary atomic faults retain the guard.
	 */
	if (interrupted_in_atomic &&
	    (was_in_kernel || on_user_return_path || !entry_frame_fault)) {
		flux_fault_note(FLUX_FAULT_ATOMIC_GUARD);
		return false;
	}
	/*
	 * A present Flux PTE that already permits the access means only the host
	 * alias is stale.  This includes SEGV_PKUERR: the Flux PTE is the
	 * authoritative application permission, while the host pkey belongs only
	 * to the SKAS alias.  Repair it directly even for the outermost fault.
	 * If the Flux PTE changes between validation and repair, fall through to
	 * the normal fault path instead of misreporting the host-alias race as a
	 * Flux SIGSEGV.  The slow path revalidates the current PTE under the MM
	 * locks and repairs the matching alias before the host context is resumed.
	 * A write to a read-only Flux PTE still takes the normal COW path below.
	 */
	if (pte_was_present && si &&
	    (si->si_code == SEGV_MAPERR ||
	     si->si_code == SEGV_ACCERR || si->si_code == SEGV_PKUERR)) {
		if (deferred && !IS_ENABLED(CONFIG_GFLUX_UINTR)) {
			if (flux_repair_present_user_alias_blocking(mm, addr, flags))
				return true;
		} else if (flux_repair_present_user_alias_atomic(mm, addr, flags)) {
			return true;
		}
	}

	/*
	 * The POSIX fault handler runs on the host pthread stack, not on the
	 * Flux task stack.  It may sleep in handle_mm_fault(), but the Flux task
	 * must not migrate while that host stack is suspended: the source CPU's
	 * pthread can otherwise reuse and overwrite the suspended frames before
	 * the task resumes on another CPU.
	 */
	migrate_disable();

	/* Enter kernel mode before resolving the Flux MM fault. */
	this_cpu_write(tls_pcpu.in_kernel, true);

	/*
	 * A host POSIX signal frame is live here and kmod has cleared UIF.  If a
	 * Flux-user fault sleeps behind another CPU's mmap or page lock, its
	 * wakeup remains a pending UINTR that cannot be consumed before this frame
	 * returns.  Avoid that circular wait: on contention, return through the
	 * libc restorer and retry the original instruction after rt_sigreturn has
	 * restored the interrupted UIF.
	 *
	 * Grow-down expansion and kernel uaccess retain the existing blocking path
	 * for now.  The protected syscall-return window is kernel-origin too: its
	 * deliberate stack prefault runs after arch_exit_to_user_mode() cleared
	 * in_kernel, but must finish before the per-CPU return slot is published.
	 * The common missing-PTE anonymous path uses Linux's per-VMA fault
	 * lock. arch_complete_mmap() prepares its anon_vma in ordinary syscall context,
	 * so an unrelated mmap/mprotect/munmap writer cannot force that fault to retry.
	 * Every other common user-VMA path retains the nonblocking mmap acquisition
	 * and asks the MM fault core not to wait on page locks.
	 *
	 * A missing hardware-UINTR frame page cannot be deferred this way.
	 * rt_sigreturn restores the interrupted UIF before the common UINTR
	 * handler has run, so hardware immediately retries the same frame stores.
	 * Complete that one fault synchronously; otherwise delivery can loop
	 * forever without consuming the notification which would make progress.
	 */
	if (!deferred && !was_in_kernel && !on_user_return_path &&
	    !entry_frame_fault) {
		vma = NULL;
		if (!pte_was_present) {
			vma = lock_vma_under_rcu(mm, addr);
			if (vma && vma_is_anonymous(vma)) {
				flags |= FAULT_FLAG_VMA_LOCK;
				vma_lock_held = true;
			} else if (vma) {
				vma_end_read(vma);
				vma = NULL;
			}
		}
		if (!vma) {
			flags |= FAULT_FLAG_RETRY_NOWAIT;
			if (!mmap_read_trylock(mm)) {
				fault = VM_FAULT_RETRY;
				goto out;
			}
			mmap_lock_held = true;
			vma = find_vma(mm, addr);
			if (vma && vma->vm_start > addr &&
			    (vma->vm_flags & VM_GROWSDOWN)) {
				mmap_read_unlock(mm);
				mmap_lock_held = false;
				flags &= ~FAULT_FLAG_RETRY_NOWAIT;
				vma = lock_mm_and_find_vma(mm, addr, NULL);
				mmap_lock_held = !!vma;
			} else if (!vma || vma->vm_start > addr) {
				mmap_read_unlock(mm);
				mmap_lock_held = false;
				vma = NULL;
			}
		}
	} else {
		vma = lock_mm_and_find_vma(mm, addr, NULL);
		mmap_lock_held = !!vma;
	}
	if (!vma) {
		flux_fault_note(FLUX_FAULT_VMA_MISSING);
		*sigp = si->si_signo = SIGSEGV;
		si->si_code = SEGV_MAPERR;
		si->si_addr = (void *)addr;
		fault = VM_FAULT_SIGSEGV;
		goto out;
	}
	/*
	 * Enforce VMA access permissions before resolving: a PROT_NONE region
	 * (no R/W/X) or a write to a non-writable VMA must deliver SIGSEGV, not
	 * be silently resolved by handle_mm_fault (which would treat PROT_NONE
	 * as a NUMA hint and let the access through). Instruction faults additionally require VM_EXEC. (A write to a writable VMA with a read-only pte is a
	 * legitimate COW fault and is allowed through.)
	 */
	if (!(vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)) ||
	    ((flags & FAULT_FLAG_WRITE) && !(vma->vm_flags & VM_WRITE)) ||
	    ((flags & FAULT_FLAG_INSTRUCTION) && !(vma->vm_flags & VM_EXEC))) {
		flux_fault_note(FLUX_FAULT_VMA_DENIED);
		/* Report the Linux VMA decision, not an internal host alias pkey. */
		*sigp = si->si_signo = SIGSEGV;
		si->si_code = SEGV_ACCERR;
		si->si_addr = (void *)addr;
		if (vma_lock_held) {
			vma_end_read(vma);
			vma_lock_held = false;
		} else if (mmap_lock_held) {
			mmap_read_unlock(mm);
			mmap_lock_held = false;
		}
		fault = VM_FAULT_SIGSEGV;
		goto out;
	}

	/*
	 * handle_userfault() returns on RETRY_NOWAIT before publishing its
	 * waitqueue/message.  An exact UFFD-WP write fault must use Linux's
	 * blocking path so the manager can observe and resolve the event.
	 * All other user faults retain the signal-side NOWAIT policy above.
	 */
	if (uffd_wp_fault)
		flags &= ~FAULT_FLAG_RETRY_NOWAIT;
	new_anon_fault = !pte_was_present && vma_is_anonymous(vma);
	/*
	 * set_ptes() cannot return its host-alias result to handle_mm_fault().  A
	 * signal-side NOWAIT install can therefore lose the alias mutex while the
	 * Flux fault still returns success.  For the anonymous first-touch path,
	 * finish that transaction synchronously with the non-destructive present-PTE
	 * repair before reporting the host fault complete.
	 *
	 * Present-PTE COW and hardware-UINTR frame faults retain their existing
	 * explicit repairs.  The kmod fast path leaves an already matching alias in
	 * place, so this completion does not create a transient PROT_NONE hole.
	 */
	if (!pte_was_present)
		flux_fault_note(flags & FAULT_FLAG_INSTRUCTION ? FLUX_FAULT_MM_MISSING_EXEC :
				flags & FAULT_FLAG_WRITE ? FLUX_FAULT_MM_MISSING_WRITE :
				FLUX_FAULT_MM_MISSING_READ);
	else
		flux_fault_note(flags & FAULT_FLAG_WRITE ? FLUX_FAULT_MM_PRESENT_WRITE :
				FLUX_FAULT_MM_PRESENT_OTHER);
	fault = handle_mm_fault(vma, addr, flags, NULL);
	if (!(fault & (VM_FAULT_RETRY | VM_FAULT_COMPLETED |
		       VM_FAULT_ERROR | VM_FAULT_SIGSEGV | VM_FAULT_SIGBUS)) &&
	    (pte_was_present || entry_frame_fault || new_anon_fault)) {
		if (entry_frame_fault)
			flux_repair_present_user_alias_locked(mm, addr);
		else if (new_anon_fault)
			alias_complete =
				flux_repair_present_user_alias_locked(mm, addr);
		else
			/* Present-PTE repair must remain non-destructive. */
			flux_ensure_alias(mm, addr);
	}
	if (vma_lock_held) {
		if (!(fault & (VM_FAULT_RETRY | VM_FAULT_COMPLETED)))
			vma_end_read(vma);
		vma_lock_held = false;
	}
	/*
	 * VM_FAULT_RETRY normally drops mmap_lock.  RETRY_NOWAIT deliberately
	 * keeps it held so this signal-side caller can unwind without sleeping.
	 */
	if (fault & VM_FAULT_COMPLETED)
		mmap_lock_held = false;
	else if ((fault & VM_FAULT_RETRY) &&
		 !(flags & FAULT_FLAG_RETRY_NOWAIT))
		mmap_lock_held = false;
	if (mmap_lock_held) {
		mmap_read_unlock(mm);
		mmap_lock_held = false;
	}
	if (!alias_complete)
		fault = VM_FAULT_RETRY;

	/*
	 * Match the native page-fault exit path: a userspace allocation that
	 * reached a memcg OOM leaves the OOM synchronization pending until the
	 * architecture calls pagefault_out_of_memory().  Without this step the
	 * task retries the same host SIGSEGV forever instead of selecting and
	 * killing a memcg victim.  Kernel-mode uaccess faults still continue
	 * to the exception-table fixup below.
	 */
	if ((fault & VM_FAULT_OOM) && !was_in_kernel) {
		pagefault_out_of_memory();
		fault &= ~VM_FAULT_OOM;
		/*
		 * Native fault return consumes a fatal signal at its user-exit
		 * boundary.  This handler instead returns through the host
		 * rt_sigreturn, so post a real self UINTR while UIF is still clear.
		 *
		 * Hardware admits it after rt_sigreturn only if interrupted UIF was
		 * set; otherwise it remains pending until a genuine later STUI.
		 */
		if (fatal_signal_pending(current))
			flux_arch_defer_fault_signal();
	}
	out:
	if (fault & VM_FAULT_RETRY)
		flux_fault_note(FLUX_FAULT_RESOLVER_RETRY);
	if (fault & (VM_FAULT_ERROR | VM_FAULT_SIGSEGV))
		flux_fault_note(FLUX_FAULT_RESOLVER_ERROR);
	this_cpu_write(tls_pcpu.in_kernel, entered_in_kernel);
	migrate_enable();

	if (fault & (VM_FAULT_SIGBUS | VM_FAULT_HWPOISON |
		     VM_FAULT_HWPOISON_LARGE)) {
		/*
		 * The host sees a missing skas alias as SIGSEGV even when the
		 * Flux fault resolver determines that the VMA fault is SIGBUS or
		 * HWPOISON (for example, a hugetlb file access beyond i_size or a
		 * MADV_HWPOISON page).  Preserve the Flux MM result and its fault
		 * address when queuing the signal.  Report poisoned
		 * pages as SIGBUS/BUS_MCEERR_AR; ordinary SIGBUS faults remain
		 * SIGBUS/BUS_ADRERR.
		 */
		*sigp = SIGBUS;
		if (si) {
			si->si_signo = SIGBUS;
			si->si_code = fault & (VM_FAULT_HWPOISON |
					       VM_FAULT_HWPOISON_LARGE) ?
				      BUS_MCEERR_AR : BUS_ADRERR;
			si->si_addr = (void *)addr;
		}
		return false;
	}
	if (fault & (VM_FAULT_ERROR | VM_FAULT_SIGSEGV))
		return false;
	return true;
}
