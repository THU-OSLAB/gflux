/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_STACK_LAYOUT_H
#define _ASM_GFLUX_STACK_LAYOUT_H

/* Syscalls and asynchronous entries share one task-owned execution stack.
 * With the persistent xstate page excluded, 32 KiB retains the former
 * 64-KiB split layout's roughly 28-KiB syscall capacity.
 */
#define THREAD_SIZE_ORDER 3
#define THREAD_SIZE (PAGE_SIZE << THREAD_SIZE_ORDER)

#endif
