/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_FAULT_H
#define _ASM_GFLUX_FAULT_H

#include <linux/signal.h>
#include <linux/types.h>

bool gflux_resolve_user_fault(int *sigp, siginfo_t *si, unsigned long addr,
			     unsigned int flags);

#endif /* _ASM_GFLUX_FAULT_H */
