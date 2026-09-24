#ifndef _ASM_UAPI_GFLUX_OPS_H
#define _ASM_UAPI_GFLUX_OPS_H

extern int gflux_mpk_uaccess_init(void);

/**
 * gflux_syscall - entry point for syscalls from user space. This function
 * enters the native R3 Linux syscall dispatcher. Arguments use Linux x86_64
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

struct pt_regs;
#include "exception.h"
extern void gflux_handle_exception(struct pt_regs *regs,
				    const struct gflux_exception *exception);

/**
 * gflux_sys_mmap - map through LibOS Linux MM and executable-byte policy
 *
 * @addr: memory address
 * @len: memory length
 * @prot: protection flags
 * @flags: flags
 * @fd: file descriptor
 * @off: offset
 *
 * Return: mmap return value.
 */
extern long gflux_sys_mmap(unsigned long addr, unsigned long len,
			  unsigned long prot, unsigned long flags,
			  unsigned long fd, unsigned long off);

typedef enum {
	GFLUX_IPI_RESCHED = 0,
	GFLUX_IPI_CALLFUNC,
	GFLUX_IPI_TICKBC,
	GFLUX_IPI_SHUTDOWN,
	GFLUX_IPI_LAST,
	GFLUX_IPI_NR = GFLUX_IPI_LAST
} gflux_ipi_type;

/**
 * gflux_irq_entry - user interrupt handler.
 */
extern void gflux_irq_entry(void);

enum {
	GFLUX_UINTR_VECTOR_TIMER = 1,
	GFLUX_UINTR_VECTOR_SIGNAL = 2,
	/* must be the last vector! */
	GFLUX_UINTR_VECTOR_IPI = 3,
	/* more IPI vectors... */
};

#define GFLUX_UINTR_VEC_IPI_BASE GFLUX_UINTR_VECTOR_IPI

#define GFLUX_FD_OFFSET (512)

#endif /* _ASM_UAPI_GFLUX_OPS_H */
