// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include "uintr.h"

/* Native Linux owns receiver identity, timers, signals and CSR lifecycle. */
int uintr_setup_percpu(struct file *file, unsigned long arg)
{
	return -EOPNOTSUPP;
}

void uintr_file_release(struct file *file)
{
}

int uintr_take_frame_fault(unsigned long arg)
{
	return -EOPNOTSUPP;
}

int uintr_init(void)
{
	return 0;
}

void uintr_exit(void)
{
}
