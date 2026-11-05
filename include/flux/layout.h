/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_LAYOUT_H
#define _FLUX_LAYOUT_H
#if defined(__riscv) && __riscv_xlen == 64
#include <flux/arch/riscv/layout.h>
#else
#include <flux/arch/x86/layout.h>
#endif
#endif
