#ifndef _ASM_UAPI_GFLUX_OPS_H
#define _ASM_UAPI_GFLUX_OPS_H

/**
 * gflux_syscall - entry point for syscalls from user space. This function
 * enters the native guest Linux syscall dispatcher. Arguments use Linux x86_64
 * syscall calling convention:
 *
 * rax: syscall number;
 * rdi, rsi, rdx, r10, r8, r9: args 1~6.
 *
 * Return: syscall return value.
 */
extern long gflux_syscall(void);

/**
 * gflux_syscall_dispatch - select the fast or full-context syscall entry
 *
 * Arguments use the standard Linux x86_64 syscall calling convention.
 */
extern long gflux_syscall_dispatch(void);

/**
 * gflux_syscall_sigreturn_nostack - rt_sigreturn entry for a restorer that
 * cannot push a synthetic return address onto a read-only signal stack
 *
 * Arguments use the standard Linux x86-64 syscall calling convention.
 */
extern long gflux_syscall_sigreturn_nostack(void);

/**
 * gflux_syscall_fast - entry point for syscalls from user space without restoring
 * registers. This function is mainly intended for fast syscall paths. Argument is
 * passed in the standard Linux x86_64 function callingconvention:
 *
 * rdi: syscall number;
 * rsi, rdx, rcx, r8, r9, 0x8(rsp): args 1~6;
 *
 * Return: syscall return value.
 */
extern long gflux_syscall_fast(long nr, long arg1, long arg2, long arg3,
			      long arg4, long arg5, long arg6);

#endif /* _ASM_UAPI_GFLUX_OPS_H */
