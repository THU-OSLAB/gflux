/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_THREAD_INFO_H
#define _ASM_GFLUX_HOST_THREAD_INFO_H

#include <asm/stack_layout.h>

#define TIF_GFLUX_RSEQ		14	/* task-owned rseq return work */
#define _TIF_GFLUX_RSEQ		(1 << TIF_GFLUX_RSEQ)

#endif /* _ASM_GFLUX_HOST_THREAD_INFO_H */
