/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_ALTERNATIVE_H
#define _ASM_GFLUX_ALTERNATIVE_H

#include <asm/asm.h>

/* The guest emits the lock prefix directly without SMP patch records. */
#ifndef __ASSEMBLY__
#define LOCK_PREFIX_HERE ""
#ifdef CONFIG_SMP
#define LOCK_PREFIX "\n\tlock; "
#else
#define LOCK_PREFIX ""
#endif
#endif

#endif
