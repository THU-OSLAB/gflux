/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_SECTIONS_H
#define _ASM_GFLUX_SECTIONS_H

#include <asm-generic/sections.h>

/* The guest linker image seeds the boot CPU's initial per-CPU base. */
extern char __per_cpu_load[];

#endif
