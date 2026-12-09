// SPDX-License-Identifier: GPL-2.0
/*
 * Load-time offset of the current CPU. The NUMA-aware allocator in
 * arch/gflux/mm/numa.c derives the final offsets and per-CPU state.
 */

#include <linux/export.h>
#include <linux/percpu.h>

#include <asm/sections.h>

#define BOOT_PERCPU_OFFSET ((unsigned long)__per_cpu_load)

DEFINE_PER_CPU_READ_MOSTLY(unsigned long, this_cpu_off) = BOOT_PERCPU_OFFSET;
EXPORT_PER_CPU_SYMBOL(this_cpu_off);
