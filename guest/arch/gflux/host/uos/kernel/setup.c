#include <linux/binfmts.h>
#include <linux/coredump.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/init_task.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/memory.h>
#include <linux/personality.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/sched/coredump.h>
#include <linux/signal.h>
#include <linux/start_kernel.h>
#include <linux/syscalls.h>
#include <linux/tick.h>

#include <asm/platform.h>
#include <asm/irq.h>
#include <asm/setup.h>
#include <asm/signal.h>
#include <asm/smp.h>
#include <asm/syscalls.h>
#include <asm/tsc.h>
#include <asm/unistd.h>
#include <asm/vdso.h>

#include <uapi/linux/sched/types.h>

unsigned long gflux_elf_hwcap, gflux_elf_hwcap2;

static unsigned int gflux_nr_cpus __initdata = NR_CPUS;

static char cmd_line[COMMAND_LINE_SIZE];

static unsigned long mem_size = MIN_MEMORY_BLOCK_SIZE;

static int __init setup_mem_size(char *str)
{
	mem_size = memparse(str, NULL);
	return 0;
}
early_param("mem", setup_mem_size);

void __init setup_arch(char **cl)
{
	int i;

	*cl = cmd_line;

	fill_cpuinfo(&boot_cpu_data);

	parse_early_param();

	init_cpu_possible(cpu_none_mask);
	for (i = 0; i < gflux_nr_cpus; i++)
		set_cpu_possible(i, true);

	bootmem_init(mem_size);
	gflux_vdso_init();
	misc_mem_init();
}

#ifdef CONFIG_SMP
static DEFINE_PER_CPU(struct cpu, cpu_devices);

static int __init topology_init(void)
{
	int i, ret;

	for_each_possible_cpu(i) {
		struct cpu *cpu = &per_cpu(cpu_devices, i);

		cpu->hotpluggable = false;
		ret = register_cpu(cpu, i);
		if (unlikely(ret))
			pr_warn("%s: register_cpu %d failed (%d)\n", __func__,
				i, ret);
	}

	return 0;
}
subsys_initcall(topology_init);
#endif

void __init __noreturn gflux_start_kernel(const struct gflux_boot_info *boot)
{
	if (boot->cpu_count < 1 || boot->cpu_count > NR_CPUS)
		panic("invalid gflux CPU count %u (expected 1..%d)",
		      boot->cpu_count, NR_CPUS);
	gflux_nr_cpus = boot->cpu_count;

	scnprintf(boot_command_line, COMMAND_LINE_SIZE, "%s mem=%llu",
		  CONFIG_BUILTIN_CMDLINE, boot->memory_size);
	memcpy(cmd_line, boot_command_line, COMMAND_LINE_SIZE);

#ifndef CONFIG_SMP
	tls_pcpu.cpu_number = 0;
#endif
	start_kernel();
}
