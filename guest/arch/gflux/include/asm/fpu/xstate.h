/* SPDX-License-Identifier: GPL-2.0 */
/* The guest owns its xstate layout and does not use upstream supervisor-state management. */
/* gflux FPU state compatibility interface for generic x86 consumers. */
#ifndef _ASM_GFLUX_FPU_XSTATE_H
#define _ASM_GFLUX_FPU_XSTATE_H

#include <asm/fpu.h>
#include <asm/fpu/api.h>

#ifndef XSAVE_YMM_SIZE
#define XSAVE_YMM_SIZE 256
#endif

#endif /* _ASM_GFLUX_FPU_XSTATE_H */
