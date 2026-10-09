/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_STACK_LAYOUT_H
#define _ASM_GFLUX_STACK_LAYOUT_H

#ifdef CONFIG_KASAN
#define KASAN_STACK_ORDER 1
#else
#define KASAN_STACK_ORDER 0
#endif

/* Syscalls and asynchronous entries share one task-owned execution stack.
 * With the persistent xstate page excluded, 32 KiB retains the former
 * 64-KiB split layout's roughly 28-KiB syscall capacity. KASAN still doubles
 * the allocation for instrumented call frames.
 */
#define THREAD_SIZE_ORDER (3 + KASAN_STACK_ORDER)
#define THREAD_SIZE (PAGE_SIZE << THREAD_SIZE_ORDER)

/* Admission floor for an IRQ handler, separate from its regs/XSAVE image. */
#define GFLUX_IRQ_ENTRY_HEADROOM (2 * PAGE_SIZE)

#endif
