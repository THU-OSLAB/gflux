#ifndef _ASM_UAPI_FLUX_HOST_OPS_H
#define _ASM_UAPI_FLUX_HOST_OPS_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <asm/mpk.h>
#else
#include <stdbool.h>
#include <kernel/asm/mpk.h>
#endif

#include <flux/layout.h>
#define FLUX_MEMORY_ADDR FLUX_PHYS_BASE

#include <flux/host/ops.h>

struct flux_host_info {
	const char *elf_interpreter;
	unsigned long hwcap, hwcap2;
	struct flux_host_operations *ops;
#ifdef CONFIG_GFLUX_SPDK
	struct flux_spdk *spdk;
#endif
	struct flux_uipi_pcpu *uipi;
	void (*main)(void *);
	unsigned long *fsbases;
	int max_cpus;
	int nr_cpus;
	/* Optional output: the init task's encoded Linux wait status. */
	int *wait_status;
	/* Architectural counter frequency; zero when calibrated by the ISA. */
	unsigned long counter_hz;
};

struct flux_rodata {
	void *syscall_fast;
	void *syscall;
	void *syscall_rewrite;
	void *syscall_sigreturn_nostack;
} __attribute__((__aligned__(4096)));

#define FLUX_RODATA_HEADER_SIZE 4096


#endif
