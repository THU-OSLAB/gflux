// SPDX-License-Identifier: GPL-2.0
/* Fast inactive-rseq notification, with one bounded admitted reader epoch. */
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/topology.h>
#include <linux/uaccess.h>

#include <asm/rseq.h>

#include <uapi/linux/rseq.h>

bool gflux_rseq_inactive_notify(struct task_struct *task, struct pt_regs *regs)
{
	struct rseq __user *rseq = task->rseq;
	struct gflux_uaccess_guard guard;
	u64 cs, cpu_ids, node_cid;
	u32 cpu = raw_smp_processor_id(), cid = task_mm_cid(task);
	unsigned long left;

	BUILD_BUG_ON(offsetof(struct rseq, cpu_id_start) != 0);
	BUILD_BUG_ON(offsetof(struct rseq, cpu_id) != 4);
	BUILD_BUG_ON(offsetof(struct rseq, rseq_cs) != 8);
	BUILD_BUG_ON(offsetof(struct rseq, node_id) != 20);
	BUILD_BUG_ON(offsetof(struct rseq, mm_cid) != 24);
	/* Successful registration guarantees 32-byte alignment: all exact
	 * accesses below fit one page. Admit the full registered extent, as the
	 * generic updater does. Keep CS/flags and any extension intact.
	 * Failed admission or a fault falls back to the original retry protocol.
	 */
	if (!gflux_uaccess_begin(rseq, task->rseq_len, &guard))
		return false;
	left = copy_user_generic(&cs, (__force void *)&rseq->rseq_cs, sizeof(cs));
	if (left || cs)
		goto fallback;
	WARN_ON_ONCE((int)cid < 0);
	cpu_ids = cpu | ((u64)cpu << 32);
	node_cid = (u32)cpu_to_node(cpu) | ((u64)cid << 32);
	/* Match inactive-CS clearing when regs is non-NULL, including its
	 * store ordering. An active critical section always uses Linux fixup.
	 */
	if (regs) {
		left = copy_user_generic((__force void *)&rseq->rseq_cs, &cs, sizeof(cs));
		if (left)
			goto fallback;
	}
	left = copy_user_generic((__force void *)&rseq->cpu_id_start,
				 &cpu_ids, sizeof(cpu_ids));
	if (left)
		goto fallback;
	left = copy_user_generic((__force void *)&rseq->node_id,
				 &node_cid, sizeof(node_cid));
	if (left)
		goto fallback;
	gflux_uaccess_end(&guard);
	return true;
fallback:
	gflux_uaccess_end(&guard);
	return false;
}
