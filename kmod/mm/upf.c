// SPDX-License-Identifier: GPL-2.0
/*
 * Cold transport for native root/table ownership. Leaf PTE updates and TLB
 * acknowledgements run inside Flux and never pass through these ioctls.
 */
#include "internal.h"
#include "fork_stats.h"

#include <flux/upf_mm.h>

#if IS_ENABLED(CONFIG_RISCV_UPF)
#include <linux/upf.h>
#include <linux/upf_mm.h>

#include <flux/arch/riscv/upf-mm.h>
#include <uapi/asm/upf.h>

static_assert(FLUX_UPF_MM_ABI == UPF_MM_DOMAIN_ABI);
static_assert(FLUX_UPF_TABLE_BIND == UPF_MM_TABLE_BIND);
static_assert(FLUX_UPF_TABLE_UNLINK == UPF_MM_TABLE_UNLINK);
static_assert(FLUX_UPF_TABLE_RELEASE == UPF_MM_TABLE_RELEASE);
static_assert(FLUX_UPF_TABLE_DROP_ROOT == UPF_MM_TABLE_DROP_ROOT);
static_assert(FLUX_UPF_VIEW_STRIDE == UPF_MM_VIEW_STRIDE);
static_assert(sizeof(pte_t) == FLUX_UPF_PTE_BYTES);
static_assert(FLUX_UPF_PAGE_SHIFT == PAGE_SHIFT);
static_assert(FLUX_UPF_PPN_MASK == UPF_PTE_PPN_MASK);
static_assert(FLUX_UPF_PKEY_MASK == UPF_PTE_PKEY_MASK);
static_assert(FLUX_UPF_FLUSH_ALL == UPF_FLUSH_ALL_CURRENT_ASID);
static_assert(FLUX_UPF_MAXWRITE == UPF_PTE_MAXWRITE);
static_assert(FLUX_UPF_MAXEXEC == UPF_PTE_MAXEXEC);
static_assert(FLUX_UPF_PERM_MASK == (UPF_PERM_PRESENT | UPF_PERM_WRITE |
				     UPF_PERM_EXECUTE | UPF_PERM_FAULT));
static_assert(FLUX_UPF_PERM_UNBIND == UPF_PERM_UNBIND);
static_assert(FLUX_UPF_PERM_UPDATE_AD == UPF_PERM_UPDATE_AD);
static_assert(FLUX_UPF_PERM_ACCESSED == UPF_PERM_ACCESSED);
static_assert(FLUX_UPF_PERM_DIRTY == UPF_PERM_DIRTY);
static_assert(FLUX_UPF_PERM_UPDATE_KEY == UPF_PERM_UPDATE_KEY);
static_assert(FLUX_UPF_PERM_KEY_MASK == UPF_PERM_KEY_MASK);
static_assert(FLUX_UPF_HW_PROTOCOL == UPF_HW_PROTOCOL);
static_assert(FLUX_UPF_OPCODE == UPF_UPDATE_OPCODE);
static_assert(FLUX_UPF_UPDATE_FUNCT3 == UPF_UPDATE_FUNCT3);
static_assert(FLUX_UPF_PHYS_FUNCT7 == UPF_PHYS_FUNCT7);
static_assert(FLUX_UPF_PERM_FUNCT7 == UPF_PERM_FUNCT7);
static_assert(FLUX_UPF_TABLE_LEVEL_PTE == UPF_MM_TABLE_LEVEL_PTE);
static_assert(FLUX_UPF_TABLE_LEVEL_PMD == UPF_MM_TABLE_LEVEL_PMD);
static_assert(FLUX_UPF_TABLE_LEVEL_ROOT == UPF_MM_TABLE_LEVEL_ROOT);
static_assert(FLUX_UPF_TABLE_SPAN_SHIFT(FLUX_UPF_TABLE_LEVEL_PTE) ==
	      UPF_MM_TABLE_SPAN_SHIFT(UPF_MM_TABLE_LEVEL_PTE));
static_assert(FLUX_UPF_TABLE_SPAN_SHIFT(FLUX_UPF_TABLE_LEVEL_PMD) ==
	      UPF_MM_TABLE_SPAN_SHIFT(UPF_MM_TABLE_LEVEL_PMD));

static int setup_domain(struct flux_mm_ctx *ctx, unsigned long argument)
{
	struct flux_upf_setup request;
	struct upf_mm_domain *domain;
	struct upf_mm_layout layout;
	int error;

	if (copy_from_user(&request, (void __user *)argument, sizeof(request)))
		return -EFAULT;
	if (request.abi != FLUX_UPF_MM_ABI || request.layout.reserved ||
	    request.layout.bootstrap_pages != FLUX_UPF_ABI_PAGES || ctx->upf_domain ||
	    !ctx->mpk_enabled ||
	    current->mm != ctx->proc0.mm)
		return -EINVAL;
	layout = (struct upf_mm_layout){
		.managed_start = request.layout.managed_start,
		.managed_end = request.layout.managed_end,
		.shared_start = request.layout.shared_start,
		.shared_end = request.layout.shared_end,
		.view_base = request.layout.view_base,
		.catalog_base = request.layout.catalog_base,
		.bootstrap_base = request.layout.bootstrap_base,
		.bootstrap_pages = request.layout.bootstrap_pages,
		.runtime_key = request.layout.runtime_key,
		.user_key = request.layout.user_key,
		.resource_permissions = request.layout.resource_permissions,
	};
	domain = upf_domain_create(request.memory_start, request.memory_bytes, &layout);
	if (IS_ERR(domain))
		return PTR_ERR(domain);
	error = upf_domain_bootstrap(domain, current->mm, request.abi_pte,
				     ARRAY_SIZE(request.abi_pte));
	if (error)
		goto fail;
	mutex_lock(&ctx->lock);
	ctx->upf_domain = domain;
	mutex_unlock(&ctx->lock);
	request.hart_mask = upf_domain_hart_mask(domain);
	return copy_to_user((void __user *)argument, &request,
			    sizeof(request)) ?
		       -EFAULT :
		       0;
fail:
	upf_domain_put(domain);
	return error;
}

static int bind_boot_root(struct flux_mm_ctx *ctx, unsigned long argument)
{
	struct flux_upf_root request;
	int error;

	if (copy_from_user(&request, (void __user *)argument, sizeof(request)))
		return -EFAULT;
	if (request.abi != FLUX_UPF_MM_ABI || request.reserved ||
	    !ctx->upf_domain || current->mm != ctx->proc0.mm)
		return -EINVAL;
	error = upf_domain_prepare(ctx->upf_domain, current->mm,
				   request.root_index);
	if (!error)
		upf_domain_refresh_boot(current->mm);
	return error;
}

/*
 * A new Flux root gets its native runtime shell only on its first real
 * switch. ctx->lock serializes two CPUs first entering the same root.
 */
static int bind_switch_root(struct flux_mm_ctx *ctx,
			    const struct flux_upf_switch *request)
{
	struct flux_proc *proc;
	int error = 0;
	u64 started;

	mutex_lock(&ctx->lock);
	proc = xa_load(&ctx->procs, request->to);
	if (proc) {
		if (proc->released ||
		    !upf_domain_root_matches(proc->mm, request->root_index))
			error = -EINVAL;
		goto unlock;
	}
	if (!ctx->exec_mm || request->to <= 0) {
		error = -EINVAL;
		goto unlock;
	}
	proc = flux_proc_alloc(GFP_KERNEL);
	if (!proc) {
		error = -ENOMEM;
		goto unlock;
	}
	flux_proc_init(proc, 1, NULL);
	proc->key = request->to;
	proc->mm = flux_dup_mm(current, ctx->exec_mm);
	if (!proc->mm) {
		error = -ENOMEM;
		goto free_proc;
	}
	error = upf_domain_prepare(ctx->upf_domain, proc->mm,
				   request->root_index);
	if (error)
		goto free_mm;
	error = xa_insert(&ctx->procs, request->to, proc, GFP_KERNEL);
	if (!error) {
		/* Ownership must be visible even if the subsequent switch fails. */
		started = flux_fork_stats_start();
		BUG_ON(upf_domain_ack(ctx->upf_domain, request->bound_offset, 1));
		flux_fork_stats_end(FLUX_FORK_STAT_UPF_ACK, started);
		goto unlock;
	}
free_mm:
	mmput(proc->mm);
free_proc:
	flux_proc_free(proc);
unlock:
	mutex_unlock(&ctx->lock);
	return error;
}

static int switch_root(struct flux_mm_ctx *ctx, unsigned long argument)
{
	struct flux_upf_switch request;
	struct flux_proc *retiring[FLUX_UPF_RETIRE_BATCH] = {};
	struct flux_proc *target;
	unsigned long bytes;
	unsigned int i;
	int error;
	u64 started;

	if (copy_from_user(&request, (void __user *)argument, sizeof(request)))
		return -EFAULT;
	if (!ctx->upf_domain || request.abi != FLUX_UPF_MM_ABI ||
	    request.to < 0 || request.from < 0 || request.to == request.from ||
	    request.count > FLUX_UPF_RETIRE_BATCH)
		return -EINVAL;
	bytes = upf_domain_page_count(ctx->upf_domain) << PAGE_SHIFT;
	if (request.to && (!IS_ALIGNED(request.bound_offset, sizeof(u64)) ||
			   request.bound_offset > bytes - sizeof(u64)))
		return -EINVAL;
	/*
	 * Validate and pin the entire retirement vector before changing SATP.
	 * Nothing after the successful switch may report a partial failure.
	 */
	for (i = 0; i < request.count; i++) {
		struct flux_upf_retire *retire = &request.retire[i];
		unsigned int previous;

		error = -EINVAL;
		if (retire->key <= 0 || retire->key == request.to ||
		    retire->reserved ||
		    !IS_ALIGNED(retire->ack_offset, sizeof(u64)) ||
		    retire->ack_offset > bytes - sizeof(u64))
			goto out;
		/* A completion word belongs to exactly one retiring root. */
		if (request.to && retire->ack_offset == request.bound_offset)
			goto out;
		for (previous = 0; previous < i; previous++) {
			if (request.retire[previous].key == retire->key ||
			    request.retire[previous].ack_offset ==
				    retire->ack_offset)
				goto out;
		}
		retiring[i] = flux_proc_get_by_key(ctx, retire->key);
		if (!retiring[i]) {
			error = -ENOENT;
			goto out;
		}
	}
	target = flux_proc_get_by_key(ctx, request.to);
	if (!target) {
		started = flux_fork_stats_start();
		error = bind_switch_root(ctx, &request);
		flux_fork_stats_end(FLUX_FORK_STAT_UPF_BIND, started);
		if (error)
			goto out;
		target = flux_proc_get_by_key(ctx, request.to);
	}
	if (!target) {
		error = -ENOENT;
		goto out;
	}
	if (!upf_domain_root_matches(target->mm, request.root_index)) {
		flux_proc_put(ctx, request.to, target);
		error = -EINVAL;
		goto out;
	}
	/* Reuse the validated reference; do not look up the same root twice. */
	error = flux_switch_mm_proc(ctx, request.from, target);
	if (error)
		goto out;
	for (i = 0; i < request.count; i++) {
		WRITE_ONCE(retiring[i]->upf_ack_offset,
			   request.retire[i].ack_offset);
		BUG_ON(flux_release_mm(ctx, request.retire[i].key));
	}
out:
	for (i = 0; i < request.count; i++)
		if (retiring[i])
			flux_proc_put(ctx, request.retire[i].key, retiring[i]);
	return error;
}

static int attach_cpu(struct flux_mm_ctx *ctx, unsigned long argument)
{
	struct flux_upf_attach attach;
	int error;

	if (!ctx->upf_domain ||
	    copy_from_user(&attach, (void __user *)argument, sizeof(attach)))
		return -EINVAL;
	error = upf_domain_attach(ctx->upf_domain, attach.handler,
				  attach.scratch, &attach.hart_bit);
	if (error)
		return error;
	return copy_to_user((void __user *)argument, &attach, sizeof(attach)) ?
		       -EFAULT :
		       0;
}

static int query_fault(unsigned long argument)
{
	struct upf_syscall_fault fault;
	int error;

	error = upf_get_fault(&fault);
	if (!error &&
	    copy_to_user((void __user *)argument, &fault, sizeof(fault)))
		error = -EFAULT;
	return error;
}

static int manage_table(struct flux_mm_ctx *ctx, unsigned long argument)
{
	struct flux_upf_table request;

	if (!ctx->upf_domain)
		return -EINVAL;
	if (copy_from_user(&request, (void __user *)argument, sizeof(request)))
		return -EFAULT;
	if (request.abi != FLUX_UPF_MM_ABI || request.reserved)
		return -EINVAL;
	return upf_domain_table(ctx->upf_domain, request.operation,
				request.root_index, request.index,
				request.address, request.level);
}

long flux_upf_ioctl(struct flux_mm_ctx *ctx, unsigned int command,
		    unsigned long argument)
{
	switch (command) {
	case FLUX_DEV_IO_UPF_SETUP:
		return setup_domain(ctx, argument);
	case FLUX_DEV_IO_UPF_ROOT:
		return bind_boot_root(ctx, argument);
	case FLUX_DEV_IO_UPF_SWITCH:
		return switch_root(ctx, argument);
	case FLUX_DEV_IO_UPF_ATTACH:
		return attach_cpu(ctx, argument);
	case FLUX_DEV_IO_UPF_FAULT:
		return query_fault(argument);
	case FLUX_DEV_IO_UPF_TABLE:
		return manage_table(ctx, argument);
	default:
		return -ENOTTY;
	}
}

void flux_upf_detach_boot(struct flux_mm_ctx *ctx)
{
	if (ctx->upf_domain)
		upf_domain_detach(ctx->upf_domain, ctx->proc0.mm);
}

void flux_upf_put(struct flux_mm_ctx *ctx)
{
	upf_domain_put(ctx->upf_domain);
	ctx->upf_domain = NULL;
}
#else
long flux_upf_ioctl(struct flux_mm_ctx *ctx, unsigned int command,
		    unsigned long argument)
{
	return -EOPNOTSUPP;
}
void flux_upf_detach_boot(struct flux_mm_ctx *ctx)
{
}

void flux_upf_put(struct flux_mm_ctx *ctx)
{
}
#endif
