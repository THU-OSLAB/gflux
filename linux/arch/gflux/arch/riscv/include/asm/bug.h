/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_BUG_H
#define _ASM_FLUX_RISCV_BUG_H

/*
 * Flux uses the generic warning/panic path. The native RISC-V header emits
 * EBREAK, which requires a supervisor BUG-table trap handler that Flux lacks.
 */
#include <asm-generic/bug.h>

#endif /* _ASM_FLUX_RISCV_BUG_H */
