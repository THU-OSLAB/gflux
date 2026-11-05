// SPDX-License-Identifier: GPL-2.0
#include "../../syscall.h"
#include <linux/mm.h>

#include <asm/cacheflush.h>
#include <asm/host_cpu.h>
#include <asm/unistd.h>
#ifdef CONFIG_GFLUX_UPF_MM
#include <asm/upf.h>
#endif

void flush_icache_range(unsigned long start, unsigned long end)
{
	flux_host_flush_icache(start, end, 0);
}

void flush_icache_mm(struct mm_struct *mm, bool local)
{
	/* Host Linux tracks the CPUs sharing the projected address space. */
	flux_host_flush_icache(0, ~0UL, local);
}

long flux_host_flush_icache(unsigned long start, unsigned long end,
			    unsigned long flags)
{
#ifdef CONFIG_GFLUX_UPF_MM
	if (flags)
		asm volatile("fence.i" ::: "memory");
	else
		flux_upf_sync_icache();
	return 0;
#else
	return host_syscall(__NR_riscv_flush_icache, start, end, flags, 0, 0,
			    0);
#endif
}
