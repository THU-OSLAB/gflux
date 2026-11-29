/* Host execve entry and execution address-space lifecycle. */

#define pr_fmt(fmt) "gflux_mm: " fmt

#include "lifecycle.h"

/**
 * gflux_execve() - execute the host execve path for a gflux request
 * @arg: userspace pointer to struct gflux_execve_args
 *
 * Return: the host execve result or a negative errno.
 */
int gflux_execve(unsigned long arg)
{
	struct pt_regs regs;
	struct gflux_execve_args args;
	long ret;
	bool map_shared = test_thread_flag(TIF_HOOK_ACTIVE);

	if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
		return -EFAULT;

	pr_debug("execve: filename=%lx, argv=%lx, envp=%lx\n",
		 (unsigned long)args.filename, (unsigned long)args.argv,
		 (unsigned long)args.envp);

	/* execve will not use the temporary regs */
	regs = *current_pt_regs();
	gflux_exec_args(&regs, (unsigned long)args.filename,
		       (unsigned long)args.argv, (unsigned long)args.envp);

	ret = gflux_sys_execve(&regs);
	if (map_shared && ret >= 0) {
		gflux_remap_stack();
	}
	return ret;
}

/**
 * gflux_copy_mm() - prepare a fork slot or duplicate the exec template
 * @ctx: MM context which will own the new slot
 * @proc_key_ptr: userspace destination for the allocated process key
 * @for_fork: true for gflux fork, false for gflux exec construction
 * @paired: also allocate a fresh guest Linux mm for the application
 *
 * Fork acquires the caller's alias gate before guest COW, but defers host
 * duplication until gflux_fork_alias_begin(), after guest dup_mmap succeeds.
 * Exec copies the runtime template recorded before the first application
 * is loaded; it never inherits application mappings or a fork gate.
 *
 * Return: 0 on success, or a negative errno.
 */
int gflux_copy_mm(struct gflux_mm_ctx *ctx, int __user *proc_key_ptr,
		 bool for_fork, bool paired)
{
	struct mm_struct *oldmm = current->mm;
	struct mm_struct *mm;
	struct gflux_proc *proc;
	u32 proc_key;
	int err;

	if (!oldmm)
		return -EINVAL;
	proc = gflux_proc_alloc(GFP_KERNEL);
	if (!proc)
		return -ENOMEM;
	gflux_proc_init(proc, 1, NULL);
	proc->for_fork = for_fork;

	if (paired) {
		if (!gflux_alloc_app_mm) {
			err = -EOPNOTSUPP;
			goto out;
		}
		proc->app_mm = gflux_alloc_app_mm();
		if (!proc->app_mm) {
			err = -ENOMEM;
			goto out;
		}
		/* The root is still unpublished and has a single owner. */
		if (WARN_ON_ONCE(proc->app_mm->map_count ||
				 proc->app_mm->pgd == oldmm->pgd)) {
			err = -EINVAL;
			goto out;
		}
	}

	if (for_fork) {
		/* Linux owns COW; gate only the projections involved in that fork. */
		err = gflux_alias_gate_acquire_mm(ctx, oldmm);
		if (err)
			goto out;
		proc->alias_gate_mm = oldmm;
	} else {
		mutex_lock(&ctx->lock);
		oldmm = ctx->exec_mm;
		if (!oldmm) {
			mutex_unlock(&ctx->lock);
			err = -ENOENT;
			goto out;
		}
		mm = gflux_dup_mm(current, oldmm);
		mutex_unlock(&ctx->lock);
		if (!mm) {
			err = -ENOMEM;
			goto out;
		}
		proc->mm = mm;
	}

	/*
	 * A reserved xarray ID has no visible proc. Complete copyout and state
	 * initialization before the one publication point; all earlier failures
	 * belong exclusively to this constructor, without RCU or active refs.
	 */
	err = xa_alloc_cyclic(&ctx->procs, &proc_key, NULL, gflux_proc_xa_limit,
			      &ctx->next_proc_key, GFP_KERNEL);
	if (err < 0)
		goto out;
	proc->key = proc_key;
	if (copy_to_user(proc_key_ptr, &proc_key, sizeof(proc_key))) {
		err = -EFAULT;
		goto out_key;
	}
	if (for_fork)
		atomic_set(&proc->alias_state, GFLUX_ALIAS_STATE_PENDING);
	err = xa_err(xa_store(&ctx->procs, proc_key, proc, GFP_KERNEL));
	if (err)
		goto out_key;

	if (paired)
		pr_debug("paired app root: key=%u fork=%d initial_vmas=0\n", proc_key, for_fork);
	return 0;

out_key:
	xa_erase(&ctx->procs, proc_key);
out:
	if (proc->app_mm)
		mmput(proc->app_mm);
	if (proc->mm) {
		gflux_alias_release_mm(ctx, proc->mm);
		mmput(proc->mm);
	}
	if (proc->alias_gate_mm)
		gflux_alias_gate_release(ctx, proc->alias_gate_mm);
	gflux_proc_free(proc);
	return err;
}

/**
 * gflux_release_mm() - release process ownership of a duplicated host mm
 * @ctx: MM context containing the process slot
 * @proc_key: nonzero key of the slot to release
 *
 * The slot is hidden from new lookups before its ownership reference is
 * dropped.  Existing active references keep the slot and host mm alive until
 * their final gflux_proc_put().
 *
 * Return: 0 on success, or a negative errno.
 */
int gflux_release_mm(struct gflux_mm_ctx *ctx, int proc_key)
{
	struct mm_struct *gate_mm;
	struct gflux_proc *proc;
	int alias_state;
	int ret;

	pr_debug("release mm for proc_key=%d\n", proc_key);

	if (proc_key <= 0)
		return -EINVAL;

	xa_lock(&ctx->procs);
	proc = xa_load(&ctx->procs, proc_key);
	if (!proc || READ_ONCE(proc->released)) {
		proc = NULL;
		ret = -ENOENT;
	} else {
		/* Publish release and transfer gate ownership as one transition. */
		WRITE_ONCE(proc->released, true);
		alias_state =
			atomic_xchg(&proc->alias_state, GFLUX_ALIAS_STATE_NONE);
		gate_mm = xchg(&proc->alias_gate_mm, NULL);
		ret = 0;
	}
	xa_unlock(&ctx->procs);

	if (!proc)
		return -ENOENT;

	if (gate_mm)
		ret = gflux_alias_gate_release(ctx, gate_mm);
	else if (WARN_ON_ONCE(alias_state != GFLUX_ALIAS_STATE_NONE))
		ret = -EINVAL;

	/* Drop exactly one process ownership reference. */
	gflux_proc_put(ctx, proc_key, proc);

	return ret;
}

/* The pid object is the key so that recycling a numeric TID cannot inherit
 * another host thread's address space. New host threads enter in the original mm.
 */
struct gflux_host_thread_mm *gflux_host_thread_mm(struct gflux_mm_ctx *ctx, int from)
{
	struct pid *pid = task_pid(current);
	unsigned long key = (unsigned long)pid;
	struct gflux_host_thread_mm *host_thread = xa_load(&ctx->host_threads, key);
	int err;

	if (host_thread)
		return host_thread;
	if (from || current->mm != ctx->proc0.mm || current->active_mm != current->mm)
		return ERR_PTR(-EINVAL);
	host_thread = kzalloc(sizeof(*host_thread), GFP_KERNEL);
	if (!host_thread)
		return ERR_PTR(-ENOMEM);
	host_thread->owner = get_pid(pid);
	err = xa_insert(&ctx->host_threads, key, host_thread, GFP_KERNEL);
	if (err) {
		put_pid(host_thread->owner);
		kfree(host_thread);
		return ERR_PTR(err);
	}
	return host_thread;
}

/* Switch the calling host thread's mm. The caller transfers its referenced
 * target on every return; proc0 has a separate context-lifetime reference.
 */
int gflux_switch_mm_proc(struct gflux_mm_ctx *ctx, int proc_key_from,
			struct gflux_proc *proc_to)
{
	struct gflux_proc *proc_from = NULL;
	struct mm_struct *mm_to = NULL, *mm_from = NULL;
	struct task_struct *p = current;
	struct gflux_host_thread_mm *host_thread;
	bool had_active;
	int proc_key_to = proc_to->key;
	int err = 0;

	if (proc_key_to < 0 || proc_key_from < 0 ||
	    proc_key_to == proc_key_from) {
		gflux_proc_put(ctx, proc_key_to, proc_to);
		return -EINVAL;
	}

	err = gflux_app_bind(proc_to);
	if (err) {
		gflux_proc_put(ctx, proc_key_to, proc_to);
		return err;
	}
	host_thread = gflux_host_thread_mm(ctx, proc_key_from);
	if (IS_ERR(host_thread)) {
		gflux_proc_put(ctx, proc_key_to, proc_to);
		return PTR_ERR(host_thread);
	}

	preempt_disable();
	had_active = host_thread->active != NULL;
	proc_from = had_active ? host_thread->active : &ctx->proc0;
	if (proc_from->key != proc_key_from) {
		err = -EINVAL;
		goto out_put;
	}

	mm_to = proc_to->mm;
	mm_from = proc_from->mm;
	if (!mm_to || !mm_from) {
		err = -ENOENT;
		goto out_put;
	}

	if (unlikely(mm_from != p->mm || mm_from != p->active_mm)) {
		err = -EINVAL;
		goto out_put;
	}

	mmget(mm_to);

#ifdef CONFIG_SCHED_MM_CID
	/*
	 * gflux switches current->mm by hand and runs the host runtime with rseq
	 * disabled. Drop the old scheduler MM-CID, but do not allocate a new one
	 * for these synthetic switches: sched_mm_cid_after_execve() can spin in
	 * mm_cid_get() under rapid gflux multiproc clone/exit workloads.
	 */
	if (gflux_compat_mm_cid_active(p))
		gflux_sched_mm_cid_before_execve(p);
#endif
	task_lock(p);
	local_irq_disable();
	gflux_proc_save_stats(proc_from, p);
	gflux_proc_restore_stats(proc_to, p);
	p->mm = p->active_mm = mm_to;
#ifdef CONFIG_MEMBARRIER
	gflux_membarrier_update_current_mm(mm_to);
#endif
	gflux_switch_mm_irqs_off(mm_from, mm_to, p);
	lru_gen_use_mm(mm_to);
	local_irq_enable();
	task_unlock(p);
	/* Transfer the target lookup reference to this host thread. */
	host_thread->active = proc_to;
	if (host_thread->thread)
		gflux_thread_set_user_mm(host_thread->thread, proc_to->app_mm);
	preempt_enable();
	/* Drop the task MM ref first; proc_from still owns the address space. */
	mmput(mm_from);
	if (had_active)
		gflux_proc_put(ctx, proc_key_from, proc_from);
	return 0;

out_put:
	preempt_enable();
	/* The last target reference may release an mm and sleep. */
	if (proc_to)
		gflux_proc_put(ctx, proc_key_to, proc_to);
	return err;
}

int gflux_switch_mm(struct gflux_mm_ctx *ctx, int proc_key_to, int proc_key_from)
{
	struct gflux_proc *proc_to;

	if (proc_key_to < 0 || proc_key_from < 0 ||
	    proc_key_to == proc_key_from)
		return -EINVAL;
	proc_to = gflux_proc_get_by_key(ctx, proc_key_to);
	if (!proc_to)
		return -ENOENT;
	return gflux_switch_mm_proc(ctx, proc_key_from, proc_to);
}
