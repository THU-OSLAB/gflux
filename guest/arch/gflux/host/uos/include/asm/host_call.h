/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_CALL_H
#define _ASM_GFLUX_HOST_CALL_H

#include <gflux/uos/boot.h>
#include <gflux/uos/abi.h>

#ifdef __ASSEMBLY__
/* Early boot and special return tails cannot use the C inline wrappers. */
#define GFLUX_HOST_SYSCALL_GATE btsq $63, %rax; syscall
#else

/* guest/host transport only. Typed callers still own operation-specific validation.
 * Keep the arities separate so a hot syscall does not materialize unused
 * argument registers. RAX carries the result; SYSCALL clobbers RCX/R11.
 */
static __always_inline long gflux_abi_syscall1(enum gflux_abi_syscall_op operation,
					       unsigned long first)
{
	long result = operation | GFLUX_HOST_SYSCALL_TAG;

	asm volatile("syscall" : "+a"(result) : "D"(first) :
		     "rcx", "r11", "memory", "cc");

	return result;
}

static __always_inline long gflux_abi_syscall2(enum gflux_abi_syscall_op operation,
					       unsigned long first,
					       unsigned long second)
{
	long result = operation | GFLUX_HOST_SYSCALL_TAG;

	asm volatile("syscall" : "+a"(result) : "D"(first), "S"(second) :
		     "rcx", "r11", "memory", "cc");

	return result;
}

static __always_inline long gflux_abi_syscall3(enum gflux_abi_syscall_op operation,
					       unsigned long first,
					       unsigned long second,
					       unsigned long third)
{
	long result = operation | GFLUX_HOST_SYSCALL_TAG;

	asm volatile("syscall" : "+a"(result) : "D"(first), "S"(second),
		     "d"(third) : "rcx", "r11", "memory", "cc");

	return result;
}

static __always_inline long gflux_abi_syscall4(enum gflux_abi_syscall_op operation,
		unsigned long first, unsigned long second,
		unsigned long third, unsigned long fourth)
{
	register unsigned long r10 asm("r10") = fourth;
	long result = operation | GFLUX_HOST_SYSCALL_TAG;

	asm volatile("syscall" : "+a"(result) : "D"(first), "S"(second),
		     "d"(third), "r"(r10) : "rcx", "r11", "memory", "cc");
	return result;
}

/* Typed notification operations share the same authorization and dispatcher.
 * Poll may enter a notification handler before returning to this continuation.
 * The host selects a checked full-frame return for that transfer; callers still
 * use
 * the ordinary SYSCALL register-clobber contract.
 */
static __always_inline long gflux_abi_notify_send(unsigned long cpu,
					       unsigned long vector)
{
	return gflux_abi_syscall2(GFLUX_HOST_SYSCALL_NOTIFY_SEND, cpu, vector);
}

static __always_inline long gflux_abi_notify_poll(void)
{
	return gflux_abi_syscall1(GFLUX_HOST_SYSCALL_NOTIFY_POLL, 0);
}

static __always_inline long gflux_abi_register_cpu(unsigned long config)
{
	return gflux_abi_syscall1(GFLUX_HOST_SYSCALL_CPU_REGISTER, config);
}

#endif /* __ASSEMBLY__ */
#endif /* _ASM_GFLUX_HOST_CALL_H */
