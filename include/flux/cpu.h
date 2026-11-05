/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_CPU_H
#define _FLUX_CPU_H

#if defined(__x86_64__)
#include <flux/arch/x86/cpu.h>
#elif defined(__riscv) && __riscv_xlen == 64
#include <flux/arch/riscv/cpu.h>
#else
#error "Flux CPU helpers are only implemented for x86-64"
#endif

#endif /* _FLUX_CPU_H */
