/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_STACKTRACE_H
#define _ASM_GFLUX_STACKTRACE_H

struct task_struct;

/*
 * Return address of the first non-scheduler frame of a blocked task, used by
 * /proc/<pid>/wchan.
 */
unsigned long __get_wchan(struct task_struct *p);

#endif /* _ASM_GFLUX_STACKTRACE_H */
