// SPDX-License-Identifier: GPL-2.0
#include <linux/seq_file.h>
#include <linux/cpu.h>
#include <linux/init.h>
#include <asm/sections.h>
#include <asm/processor.h>
#include <asm/elf.h>
#include <asm/host_ops.h>
#include <asm/boot.h>
#include <uapi/asm/flux_ops.h>

struct flux_cpuinfo boot_cpu_data;

void fill_cpuinfo(struct flux_cpuinfo *cpu)
{
	struct flux_riscv_gate *gate = flux_riscv_gate();

	cpu->hwcap = ELF_HWCAP;
	this_cpu_write(tls_pcpu.host_gp, gate->host_gp);
	this_cpu_write(tls_pcpu.host_fsbase, gate->host_tp);
	this_cpu_write(tls_pcpu.entry_stack, (unsigned long)gate);
	gate->phase = FLUX_GATE_KERNEL;
}

void __init flux_arch_bootstrap_cpu(void)
{
	unsigned long offset = 0;
#ifdef CONFIG_SMP
	unsigned int cpu;

	offset = (unsigned long)__per_cpu_load - (unsigned long)__per_cpu_start;
	/* Publish an offset, not a PIE load address, before any AP uses per_cpu. */
	for (cpu = 0; cpu < NR_CPUS; cpu++)
		__per_cpu_offset[cpu] = offset;
#endif
	flux_arch_set_percpu(offset);
}

#ifdef CONFIG_SMP
DECLARE_EARLY_PER_CPU(bool, init_done);

void __init flux_arch_setup_secondary(int cpu)
{
	while (!smp_load_acquire(&early_per_cpu(init_done, 0)))
		cpu_relax();
	flux_arch_init_ipi(cpu);
}
#endif

void flux_arch_set_percpu(unsigned long offset)
{
	struct flux_riscv_gate *gate = flux_riscv_gate();
	struct tls_pcpu *pcpu = (void *)((unsigned long)&tls_pcpu + offset);

	BUILD_BUG_ON(offsetof(struct tls_pcpu, cpu_offset));
	pcpu->cpu_offset = offset;
	pcpu->entry_stack = (unsigned long)gate;
	gate->offset = offset;
	gate->pcpu = (unsigned long)pcpu;
	gate->phase = FLUX_GATE_KERNEL;
	asm volatile("mv s11, %0" : : "r"(pcpu) : "memory");
}

void flux_arch_init_ipi(int cpu)
{
	/* Linux publishes all sender/receiver capabilities before kernel entry. */
}

static void *cpu_start(struct seq_file *seq, loff_t *pos)
{
	unsigned int cpu = cpumask_next(*pos - 1, cpu_online_mask);

	*pos = cpu;
	return cpu < nr_cpu_ids ? (void *)(unsigned long)(cpu + 1) : NULL;
}

static void *cpu_next(struct seq_file *seq, void *v, loff_t *pos)
{
	++*pos;
	return cpu_start(seq, pos);
}

static void cpu_stop(struct seq_file *seq, void *v)
{
}

static int cpu_show(struct seq_file *seq, void *v)
{
	unsigned long cpu = (unsigned long)v - 1;

	seq_printf(seq,
		   "processor\t: %lu\n"
		   "isa\t\t: rv64imafdc\n"
		   "mmu\t\t: sv39\n\n",
		   cpu);
	return 0;
}

const struct seq_operations cpuinfo_op = {
	.start = cpu_start,
	.next = cpu_next,
	.stop = cpu_stop,
	.show = cpu_show,
};
