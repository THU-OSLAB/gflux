// SPDX-License-Identifier: GPL-2.0
/* Both PKS backends require exclusive use of PKRS on every online CPU. */
#include <linux/cpuhotplug.h>
#include <asm/processor.h>
#include "cpu_regs.h"
#include "pks.h"

static int check_cpu(unsigned int cpu)
{
	u32 a, b, c, d;
	u64 pkrs;

	cpuid_count(7, 0, &a, &b, &c, &d);
	if (!(c & BIT(31)) || !(read_cr0() & X86_CR0_WP) ||
	    (__read_cr4() & GFLUX_CR4_PKS) ||
	    gflux_rdmsr_safe(GFLUX_PKRS_MSR, &pkrs) || pkrs) {
		pr_err("gflux: CPU %u requires available PKS and CR0.WP\n", cpu);
		return -ENODEV;
	}
	return 0;
}

static int pks_state;

int __init gflux_pks_init(void)
{
	pks_state = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "gflux/pks:online",
				      check_cpu, NULL);
	return min(pks_state, 0);
}

void gflux_pks_exit(void)
{
	cpuhp_remove_state(pks_state);
}
