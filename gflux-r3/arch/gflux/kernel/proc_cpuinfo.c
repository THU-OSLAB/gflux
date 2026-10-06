// SPDX-License-Identifier: GPL-2.0
/* Native /proc/cpuinfo records; capabilities come from boot CPU discovery. */
#include <linux/seq_file.h>
#include <linux/cpu.h>

#include <asm/cpufeature.h>

static void *cpuinfo_start(struct seq_file *m, loff_t *pos)
{
	if (*pos >= nr_cpu_ids)
		return NULL;

	return (void *)(unsigned long)(*pos + 1);
}

static void *cpuinfo_next(struct seq_file *m, void *v, loff_t *pos)
{
	(*pos)++;
	return cpuinfo_start(m, pos);
}

static void cpuinfo_stop(struct seq_file *m, void *v)
{
}

static int show_cpuinfo(struct seq_file *m, void *v)
{
	unsigned int cpu = (unsigned long)v - 1;
	unsigned int i;

	/*
	 * Expose one conventional record for every gFlux virtual CPU.  gFlux does
	 * not model SMT or packages separately, so present the virtual CPUs as
	 * distinct cores in one virtual package.
	 */
	seq_printf(m, "processor\t: %u\n", cpu);
	seq_puts(m, "vendor_id\t: gFlux\n");
	seq_puts(m, "model name\t: gFlux virtual CPU\n");
	seq_puts(m, "physical id\t: 0\n");
	seq_printf(m, "siblings\t: %u\n", nr_cpu_ids);
	seq_printf(m, "core id\t\t: %u\n", cpu);
	seq_printf(m, "cpu cores\t: %u\n", nr_cpu_ids);

	/* All gFlux CPUs use the capabilities collected during native boot. */
	seq_puts(m, "flags\t\t:");
	for (i = 0; i < NCAPINTS * 32; i++)
		if (boot_cpu_has(i) && x86_cap_flags[i])
			seq_printf(m, " %s", x86_cap_flags[i]);
	seq_puts(m, "\n\n");

	return 0;
}

const struct seq_operations cpuinfo_op = {
	.start	= cpuinfo_start,
	.next	= cpuinfo_next,
	.stop	= cpuinfo_stop,
	.show	= show_cpuinfo,
};
