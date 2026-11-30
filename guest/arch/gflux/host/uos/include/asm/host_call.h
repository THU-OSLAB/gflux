/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_CALL_H
#define _ASM_GFLUX_HOST_CALL_H

#include <gflux/uos/abi.h>
#include <gflux/uos/boot.h>

#ifdef __ASSEMBLY__
/* Early boot cannot use the C inline wrappers. */
#define GFLUX_HOST_SYSCALL_GATE btsq $63, %rax; syscall
#else

/* guest/host transport only. Typed callers still own operation-specific
 * validation. RAX carries the result; SYSCALL clobbers RCX/R11.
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

/* Post guest event `vector` to CPU `cpu` (a Linux logical CPU number). */
static __always_inline long gflux_abi_post(unsigned long cpu, unsigned long vector)
{
	return gflux_abi_syscall1(GFLUX_HOST_SYSCALL_POST,
				  (vector << 32) | (cpu & 0xffffffff));
}

#endif /* __ASSEMBLY__ */
#endif /* _ASM_GFLUX_HOST_CALL_H */
