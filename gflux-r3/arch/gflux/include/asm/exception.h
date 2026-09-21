/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_EXCEPTION_H
#define _ASM_GFLUX_EXCEPTION_H

#include <uapi/asm/gflux_exception.h>

struct pt_regs;


/* Hardware PF privilege bit 2 cannot classify a gFlux application: the
 * application and the Linux library kernel both execute at CPL3.
 */
static inline _Bool gflux_fault_access_error(unsigned long error,
					    _Bool read, _Bool write, _Bool execute)
{
	if (error & GFLUX_PF_PKEY)
		return 1;
	if (error & GFLUX_PF_INSTRUCTION)
		return !execute;
	if (error & GFLUX_PF_WRITE)
		return !write;
	if (error & GFLUX_PF_PRESENT)
		return 1;
	return !(read || write || execute);
}

/* The entry glue must copy registers onto the current Linux task's stack,
 * save interrupted FS/FPU state, classify regs->umode from the interrupted
 * gFlux domain (both domains are CPL3), and release any CPU-owned r0 entry
 * slot before permitting this handler to sleep. Exit consumes Linux pending
 * signals and commits the resulting register frame through the r0 return ABI.
 */
void gflux_handle_exception(struct pt_regs *regs,
			    const struct gflux_exception *exception);

#endif
