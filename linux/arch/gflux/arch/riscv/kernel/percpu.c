// SPDX-License-Identifier: GPL-2.0
#include <linux/percpu.h>
#include <linux/init.h>
#include <linux/export.h>
#include <asm/current.h>
#include <asm/sections.h>
#include <asm/boot.h>

DECLARE_EARLY_PER_CPU(bool, init_done);
DECLARE_EARLY_PER_CPU(bool, boot_flag);

unsigned long __per_cpu_offset[NR_CPUS] __ro_after_init;
EXPORT_SYMBOL(__per_cpu_offset);

void __init setup_per_cpu_areas(void)
{
	unsigned int cpu;
	int ret = pcpu_embed_first_chunk(PERCPU_MODULE_RESERVE,
					 PERCPU_DYNAMIC_RESERVE, PAGE_SIZE,
					 NULL, NULL);

	if (ret)
		panic("cannot allocate RV64 per-CPU areas");
	for_each_possible_cpu(cpu) {
		__per_cpu_offset[cpu] = (unsigned long)pcpu_base_addr -
					(unsigned long)__per_cpu_start +
					pcpu_unit_offsets[cpu];
		per_cpu(tls_pcpu.cpu_number, cpu) = cpu;
		per_cpu(init_done, cpu) = init_done_early_map[cpu];
		per_cpu(boot_flag, cpu) = boot_flag_early_map[cpu];
	}
	smp_store_release(&init_done_early_ptr, NULL);
	smp_store_release(&boot_flag_early_ptr, NULL);
	flux_arch_set_percpu(__per_cpu_offset[0]);
}
