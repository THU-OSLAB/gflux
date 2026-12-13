// SPDX-License-Identifier: GPL-2.0
/* A host thread keeps its control mm_users reference while attached.
 * BIND changes Linux's current mm and the hardware root together. I/O
 * uses the normal syscall table and never passes through this module.
 */
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/irq_work.h>
#include <linux/mm.h>
#include <linux/preempt.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include "entry/cpu_regs.h"
#include "entry/pks.h"
#include "vcpu.h"
#include "aspace.h"
#include "entry/syscall.h"
#include "entry/detach.h"

/* exit_mm() already dropped the running mm. The original control
 * reference and the active aspace must outlive the final schedule-out.
 */
static void release_vcpu(struct work_struct *work)
{
	struct gflux_vcpu *vcpu = container_of(work, struct gflux_vcpu, free);

	irq_work_sync(&vcpu->dead);
	mmput(vcpu->ctx->control_mm);
	gflux_aspace_put(vcpu->aspace);
	/* The file reference also protects the registered state page. */
	fput(vcpu->binding.file);
}

static void vcpu_dead(struct irq_work *irq)
{
	struct gflux_vcpu *vcpu = container_of(irq, struct gflux_vcpu, dead);

	queue_work(gflux_vcpu_reaper, &vcpu->free);
}

void gflux_vcpu_load(struct gflux_vcpu *vcpu)
{
	gflux_cr4_update_irqsoff(GFLUX_CR4_PKS, 0);
	if (vcpu->ctx->landing)
		gflux_detach_load(vcpu);
	gflux_syscall_load();
}

void gflux_vcpu_unload(struct gflux_vcpu *vcpu, struct task_struct *next)
{
	gflux_syscall_restore();
	if (vcpu->ctx->landing)
		gflux_detach_unload();
	gflux_cr4_update_irqsoff(0, GFLUX_CR4_PKS);
}

/* Registration belongs to the host task and survives BIND(0).
 * Only an active binding owns the extra file and mm references.
 */
struct gflux_vcpu *gflux_current_vcpu(struct gflux_mm_ctx *ctx)
{
	struct gflux_vcpu *vcpu;
	unsigned long index;

	/* The scheduler reloads the current binding on every migration. */
	vcpu = raw_cpu_read(gflux_detach_cpu.vcpu);
	if (vcpu && vcpu->ctx == ctx)
		return vcpu;
	xa_for_each(&ctx->vcpus, index, vcpu)
		if (vcpu->task == current)
			return vcpu;
	return NULL;
}

int gflux_vcpu_register(struct gflux_mm_ctx *ctx, unsigned long state)
{
	struct gflux_vcpu *vcpu;
	int err;

	if (current->mm != ctx->control_mm)
		return -EXDEV;
	if (gflux_current_vcpu(ctx))
		return -EBUSY;
	vcpu = gflux_vcpu_alloc(ctx, state);
	if (IS_ERR(vcpu))
		return PTR_ERR(vcpu);
	if (ctx->landing) {
		/* Both CPLs keep guest rights until Linux needs to run. */
		vcpu->state->publish.switch_root = 0;
		err = gflux_stack_register(vcpu);
		if (err) {
			gflux_vcpu_free_state(vcpu);
			return err;
		}
	}
	init_irq_work(&vcpu->dead, vcpu_dead);
	INIT_WORK(&vcpu->free, release_vcpu);
	err = xa_insert(&ctx->vcpus, vcpu->state->cpu, vcpu, GFP_KERNEL);
	if (err)
		gflux_vcpu_free_state(vcpu);
	return err;
}

int gflux_aspace_bind(struct file *file, u32 key)
{
	struct gflux_mm_ctx *ctx = file->private_data;
	struct gflux_vcpu *vcpu = gflux_current_vcpu(ctx);
	struct gflux_aspace *next, *prev;

	if (!vcpu)
		return -ENOENT;
	prev = vcpu->aspace;
	if (current->mm != (prev ? prev->mm : ctx->control_mm))
		return -EXDEV;
	if (!key) {
		if (!prev)
			return 0;
		preempt_disable();
		gflux_vcpu_stop(vcpu);
		gflux_mm_switch(ctx->control_mm, &vcpu->binding.attachment);
		preempt_enable();
		vcpu->aspace = NULL;
		fput(vcpu->binding.file);
		vcpu->binding.file = NULL;
	} else {
#ifdef CONFIG_RSEQ
		/* Control TLS is unavailable while running an application. */
		if (!prev && current->rseq)
			return -EBUSY;
#endif
		next = gflux_aspace_get(ctx, key);
		if (!next)
			return -ENOENT;
		if (next == prev) {
			gflux_aspace_put(next);
			return 0;
		}
		mmget(next->mm);
		if (!prev) {
			vcpu->binding.file = get_file(file);
			vcpu->binding.attachment.origin = ctx->control_mm;
		}
		preempt_disable();
		gflux_mm_switch(next->mm, &vcpu->binding.attachment);
		vcpu->aspace = next;
		if (!prev)
			gflux_vcpu_start(vcpu);
		preempt_enable();
		if (!prev)
			return 0;
	}
	mmput(prev->mm);
	gflux_aspace_put(prev);
	return 0;
}
