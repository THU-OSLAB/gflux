/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_R0_CALL_H
#define _ASM_GFLUX_R0_CALL_H

#include <uapi/gflux/boot.h>
#include <uapi/gflux/abi.h>

#ifdef __ASSEMBLY__
/* Early boot and special return tails cannot use the C inline wrappers. */
#define GFLUX_R0_SYSCALL_GATE btsq $63, %rax; syscall
#else

/* R3/R0 transport only. Typed callers still own operation-specific validation.
 * Keep the three arities separate so a hot syscall does not materialize unused
 * argument registers. RAX carries the result; SYSCALL clobbers RCX/R11.
 */
static __always_inline long gflux_r0_syscall1(enum gflux_r0_syscall_op operation,
					       unsigned long first)
{
	long result = operation | GFLUX_R0_SYSCALL_TAG;

	asm volatile("syscall" : "+a"(result) : "D"(first) :
		     "rcx", "r11", "memory", "cc");

	return result;
}

static __always_inline long gflux_r0_syscall2(enum gflux_r0_syscall_op operation,
					       unsigned long first,
					       unsigned long second)
{
	long result = operation | GFLUX_R0_SYSCALL_TAG;

	asm volatile("syscall" : "+a"(result) : "D"(first), "S"(second) :
		     "rcx", "r11", "memory", "cc");

	return result;
}

static __always_inline long gflux_r0_syscall3(enum gflux_r0_syscall_op operation,
					       unsigned long first,
					       unsigned long second,
					       unsigned long third)
{
	long result = operation | GFLUX_R0_SYSCALL_TAG;

	asm volatile("syscall" : "+a"(result) : "D"(first), "S"(second),
		     "d"(third) : "rcx", "r11", "memory", "cc");

	return result;
}

/* Typed notification operation on the same syscall transport and dispatcher. */
static __always_inline long gflux_r0_notify_send(unsigned long cpu,
                                               unsigned long vector)
{
	return gflux_r0_syscall2(GFLUX_R0_SYSCALL_NOTIFY_SEND, cpu, vector);
}

/* Poll and handler registration retain their frame-changing interrupt ABI. */
static __always_inline void gflux_r0_notify_poll(void)
{
	asm volatile("int %0" : : "i"(GFLUX_NOTIFY_POLL_VECTOR) :
		     "memory", "cc");
}

static __always_inline long gflux_r0_register_handlers(unsigned long handler,
						 unsigned long fault,
						 unsigned long stack,
						 unsigned long notify)
{
	long result;

	asm volatile("int %5" : "=a"(result) : "D"(handler), "S"(fault),
		     "d"(stack), "c"(notify), "i"(GFLUX_REGISTER_HANDLERS_VECTOR) :
		     "memory", "cc");
	return result;
}

#endif /* __ASSEMBLY__ */
#endif /* _ASM_GFLUX_R0_CALL_H */
