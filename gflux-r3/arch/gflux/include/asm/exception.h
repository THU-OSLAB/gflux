/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_EXCEPTION_H
#define _ASM_GFLUX_EXCEPTION_H

#include <uapi/gflux/exception.h>

struct pt_regs;
struct gflux_context;
struct xregs_state;

#ifdef __KERNEL__
struct gflux_exception_registration;
void gflux_prepare_exceptions(struct gflux_exception_registration *config);
#ifdef CONFIG_GFLUX_SELFTEST
u64 gflux_fault_count(void);
#endif
void __noreturn gflux_exception_entry(struct gflux_context *context,
				    struct xregs_state *xstate);
#endif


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
 * signals and restores the resulting register frame locally in CPL3.
 */
void gflux_handle_exception(struct pt_regs *regs,
			    const struct gflux_exception *exception);

#endif
