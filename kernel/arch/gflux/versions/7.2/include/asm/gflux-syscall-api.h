/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_SYSCALL_API_H
#define _ASM_GFLUX_SYSCALL_API_H

/* gFlux signal restorers are supplied by libc; its vDSO has no restorer. */
static inline bool arch_syscall_is_vdso_sigreturn(struct pt_regs *regs)
{
	return false;
}

#endif
