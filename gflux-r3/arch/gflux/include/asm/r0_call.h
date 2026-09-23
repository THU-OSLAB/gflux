/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_R0_CALL_H
#define _ASM_GFLUX_R0_CALL_H

#include <uapi/asm/gflux_boot.h>
#include <uapi/gflux_abi.h>

#ifdef __ASSEMBLY__
/* Early boot and special return tails cannot use the C inline wrappers. */
#define GFLUX_R0_SERVICE_GATE int $GFLUX_SERVICE_VECTOR
#else

/* R3/R0 transport only. Typed callers still own operation-specific validation.
 * Keep the three arities separate so a hot service does not materialize unused
 * argument registers. The gate's output is RAX; it preserves other GPRs.
 */
static __always_inline long gflux_r0_service1(unsigned long operation,
					       unsigned long first)
{
	long result = operation;

	asm volatile("int %2" : "+a"(result) : "D"(first),
		     "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

static __always_inline long gflux_r0_service2(unsigned long operation,
					       unsigned long first,
					       unsigned long second)
{
	long result = operation;

	asm volatile("int %3" : "+a"(result) : "D"(first), "S"(second),
		     "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

static __always_inline long gflux_r0_service3(unsigned long operation,
					       unsigned long first,
					       unsigned long second,
					       unsigned long third)
{
	long result = operation;

	asm volatile("int %4" : "+a"(result) : "D"(first), "S"(second),
		     "d"(third), "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

/* Notification and registration use dedicated vectors, but share this one
 * audited R3/R0 transport boundary rather than open-coded gates at callers.
 */
static __always_inline long gflux_r0_notify_send(unsigned long cpu,
						  unsigned long vector)
{
	long result;

	asm volatile("int %3" : "=a"(result) : "D"(cpu), "S"(vector),
		     "i"(GFLUX_NOTIFY_SEND_VECTOR) : "memory", "cc");
	return result;
}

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
