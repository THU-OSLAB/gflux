// SPDX-License-Identifier: GPL-2.0
/* A software IRQ endpoint follows a Linux worker even when its vCPU is shared. */
#include <linux/anon_inodes.h>
#include <linux/bitops.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <gflux/linux/abi.h>
#include "chardev.h"

struct flux_worker_irq {
	struct pid *receiver;
	struct pid *group;
	struct mutex lock;
	unsigned long pending;
};

static long worker_irq_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct flux_worker_irq *irq = file->private_data;
	struct task_struct *target;
	long ret = 0;

	if (task_tgid(current) != irq->group)
		return -EPERM;

	mutex_lock(&irq->lock);
	switch (cmd) {
	case FLUX_WORKER_IRQ_POST:
		if (arg >= FLUX_WORKER_IRQ_VECTORS) {
			ret = -EINVAL;
			break;
		}
		target = get_pid_task(irq->receiver, PIDTYPE_PID);
		if (!target) {
			ret = -ESRCH;
			break;
		}
		/* The mutex orders publication with claim, including self-posts. */
		if (!irq->pending)
			ret = send_sig(FLUX_WORKER_IRQ_SIGNAL, target, 0);
		if (!ret)
			irq->pending |= BIT(arg);
		put_task_struct(target);
		break;
	case FLUX_WORKER_IRQ_CLAIM:
		if (task_pid(current) != irq->receiver) {
			ret = -EPERM;
			break;
		}
		if (arg) {
			ret = -EINVAL;
			break;
		}
		ret = fls_long(irq->pending);
		if (ret)
			irq->pending &= ~BIT(ret - 1);
		break;
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&irq->lock);
	return ret;
}

static int worker_irq_release(struct inode *inode, struct file *file)
{
	struct flux_worker_irq *irq = file->private_data;

	put_pid(irq->receiver);
	put_pid(irq->group);
	kfree(irq);
	return 0;
}

static const struct file_operations worker_irq_ops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = worker_irq_ioctl,
	.release = worker_irq_release,
};

int flux_worker_irq_bind(void)
{
	struct flux_worker_irq *irq;
	int fd;

	irq = kzalloc(sizeof(*irq), GFP_KERNEL);
	if (!irq)
		return -ENOMEM;
	irq->receiver = get_task_pid(current, PIDTYPE_PID);
	irq->group = get_task_pid(current, PIDTYPE_TGID);
	mutex_init(&irq->lock);
	fd = anon_inode_getfd("gflux-worker-irq", &worker_irq_ops, irq,
			      O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		put_pid(irq->receiver);
		put_pid(irq->group);
		kfree(irq);
	}
	return fd;
}
