#include <linux/memory.h>
#include <linux/kernel.h>
#include <linux/binfmts.h>
#include <linux/coredump.h>
#include <linux/sched/coredump.h>
#include <linux/init.h>
#include <linux/init_task.h>
#include <linux/personality.h>
#include <linux/fs.h>
#include <linux/reboot.h>
#include <linux/start_kernel.h>
#include <linux/sched.h>
#include <linux/signal.h>
#include <linux/syscalls.h>
#include <linux/device.h>
#include <uapi/linux/sched/types.h>
#include <linux/tick.h>
#include <linux/memblock.h>
#include <asm/host_ops.h>
#include <asm/unistd.h>
#include <asm/setup.h>
#include <asm/syscalls.h>
#include <asm/smp.h>
#include <asm/kasan.h>
#include <asm/spdk.h>
#include <asm/gflux_ops.h>
#include <asm/host_dev.h>
#include <asm/signal.h>
#include <asm/vdso.h>

#include <asm/x86/tsc.h>

#include <asm/x86/uintr.h>

extern struct gflux_uipi_pcpu gflux_uipi[NR_CPUS];

int is_running;

struct gflux_host_operations *gflux_ops __read_mostly;
unsigned long *gflux_host_fsbases __read_mostly;
struct gflux_spdk *gflux_spdk __read_mostly;
struct gflux_spdk_operations *gflux_spdk_ops __read_mostly;
static void (*gflux_main_entry)(void *);
const char *gflux_elf_interpreter;
unsigned long gflux_elf_hwcap, gflux_elf_hwcap2;

static unsigned int gflux_nr_cpus __initdata = NR_CPUS;

static char cmd_line[COMMAND_LINE_SIZE];
static char *cmd_line_ptr __initdata = boot_command_line;
static int cmd_line_len __initdata = COMMAND_LINE_SIZE;

DEFINE_EARLY_PER_CPU(bool, init_done, false);
DEFINE_EARLY_PER_CPU(bool, boot_flag, false);

char **early_debug_buf;

long gflux_panic_blink(int state)
{
	gflux_ops_panic();
	return 0;
}

static unsigned long mem_size = MIN_MEMORY_BLOCK_SIZE;
static unsigned long dma_size = 0;

static int __init setup_mem_size(char *str)
{
	mem_size = memparse(str, NULL);
	return 0;
}
early_param("mem", setup_mem_size);

static int __init setup_dma_size(char *str)
{
#ifdef CONFIG_ZONE_DMA
	dma_size = memparse(str, NULL);
	if (dma_size && dma_size < MIN_MEMORY_BLOCK_SIZE)
		dma_size = MIN_MEMORY_BLOCK_SIZE;
#endif
	return 0;
}
early_param("dma_size", setup_dma_size);

void __init setup_arch(char **cl)
{
	int i;

	*cl = cmd_line;

	panic_blink = gflux_panic_blink;

	fill_cpuinfo(&boot_cpu_data);

	parse_early_param();

	reset_cpu_possible_mask();
	for (i = 0; i < gflux_nr_cpus; i++)
		set_cpu_possible(i, true);

	bootmem_init(mem_size, dma_size);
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

static __init void cmd_line_append_va(const char *fmt, va_list ap)
{
	int ret;

	ret = vsnprintf(cmd_line_ptr, cmd_line_len, fmt, ap);

	if (ret > 0) {
		cmd_line_ptr += ret;
		cmd_line_len -= ret;
	}
}

static inline __init void cmd_line_append(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	cmd_line_append_va(fmt, ap);
	va_end(ap);
}

static void gflux_uintr_init_ipi(int cpu)
{
	while (!gflux_ops)
		cpu_relax();
	gflux_ops->uintr_register_ipi(cpu, GFLUX_IPI_RESCHED);
	gflux_ops->uintr_register_ipi(cpu, GFLUX_IPI_CALLFUNC);
	gflux_ops->uintr_register_ipi(cpu, GFLUX_IPI_TICKBC);
	gflux_ops->uintr_register_ipi(cpu, GFLUX_IPI_SHUTDOWN);
}

void __init __noreturn gflux_start_kernel(struct gflux_host_info *host,
					 const char *fmt, ...)
{
	int i;
	va_list ap;

	/* init host ops */
	gflux_ops = host->ops;
	gflux_elf_interpreter = host->elf_interpreter;
	gflux_elf_hwcap = host->hwcap;
	gflux_elf_hwcap2 = host->hwcap2;
	if (host->nr_cpus < 1 || host->nr_cpus > NR_CPUS)
		panic("invalid gFlux CPU count %d (expected 1..%d)",
		      host->nr_cpus, NR_CPUS);
	gflux_nr_cpus = host->nr_cpus;

	gflux_host_fsbases = host->fsbases;
#ifdef CONFIG_GFLUX_SPDK
	gflux_spdk = host->spdk;
	gflux_spdk_ops = &gflux_spdk->ops;
#endif
	gflux_main_entry = host->main;

	/* init early debug buffer */
	early_debug_buf =
		(char **)gflux_ops->mem_alloc(host->max_cpus * sizeof(char *));
	for (i = 0; i < host->max_cpus; i++)
		early_debug_buf[i] = (char *)gflux_ops->mem_alloc(4096);


	/* init command line */
	cmd_line_append("%s ", CONFIG_BUILTIN_CMDLINE);
	va_start(ap, fmt);
	cmd_line_append_va(fmt, ap);
	va_end(ap);
	memcpy(cmd_line, boot_command_line, COMMAND_LINE_SIZE);

#ifndef CONFIG_SMP
	tls_pcpu.cpu_number = 0;
	tls_pcpu.host_tid = gflux_ops_gettid_raw();
#endif

	/* init uintr ipi */
	gflux_uintr_init_ipi(0);

#ifdef CONFIG_SMP
	early_per_cpu(init_done, 0) = true;
	for (i = 1; i < gflux_nr_cpus; i++) {
		while (!early_per_cpu(init_done, i))
			cpu_relax();
	}
#else
	early_per_cpu(init_done, 0) = true;
#endif

	/* copy uipi info after all init done */

	start_kernel();
}

#ifdef CONFIG_SMP
void __init __noreturn gflux_start_kernel_secondary(int cpu)
{
	gflux_uintr_init_ipi(cpu);

	while (!early_per_cpu(init_done, 0))
		cpu_relax();

	early_per_cpu(init_done, cpu) = true;

	while (!early_per_cpu(boot_flag, cpu))
		cpu_relax();

	start_secondary(cpu);
}
#endif

void gflux_may_change_sched_class(struct task_struct *p)
{
#ifdef CONFIG_GFLUX_SCHED_FIFO
	{
		struct sched_param param = { .sched_priority = 1 };
		sched_setscheduler_nocheck(p, SCHED_FIFO, &param);
		pr_info("setup: fifo scheduler\n");
	}
#elif defined(CONFIG_GFLUX_SCHED_RR)
	{
		struct sched_param param = { .sched_priority = 1 };
		sched_setscheduler_nocheck(p, SCHED_RR, &param);
		pr_info("setup: round-robin scheduler\n");
	}
#else
	/* no-op */
	pr_info("setup: normal scheduler\n");
#endif
}

void *gflux_kmalloc(unsigned long size)
{
	return kmalloc(size, irqs_disabled() ? GFP_ATOMIC : GFP_KERNEL);
}

void gflux_kfree(const void *addr)
{
	kfree(addr);
}

int gflux_is_kernel_memory(const void *ptr)
{
	unsigned long addr = (unsigned long)ptr;

	return addr >= memory_start && addr < memory_end;
}
