/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_KERNEL_ABI_H
#define _ASM_FLUX_RISCV_KERNEL_ABI_H

/* Native callers enter the assembly bridges with their own callee-saved s11. */
#define flux_start_kernel __flux_start_kernel
#define flux_start_kernel_secondary __flux_start_kernel_secondary
#define flux_mpk_uaccess_init __flux_mpk_uaccess_init
#define flux_signal_handler __flux_signal_handler
#define flux_sys_mmap __flux_sys_mmap
#define flux_kmalloc __flux_kmalloc
#define flux_kfree __flux_kfree
#define flux_is_kernel_memory __flux_is_kernel_memory
#define flux_kernel_exec __flux_kernel_exec

#endif
