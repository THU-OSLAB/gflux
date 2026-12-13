/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_HOST_OPS_H
#define _GFLUX_HOST_OPS_H

/* In-process contract between the host process and the guest image. The
 * host maps guest RAM at GFLUX_PHYS_BASE before it starts the guest.
 */
struct gflux_host_operations {
	/* Borrowed for the lifetime of the guest image. */
	int diagnostics_fd;
	/* Borrowed nonblocking signalfd for manager requests. */
	int control_fd;
	/* Leave the guest on the calling host thread; does not return. */
	void (*thread_longjmp)(int cpu);
};

struct gflux_host_info {
	const char *elf_interpreter;
	unsigned long hwcap, hwcap2;
	struct gflux_host_operations *ops;
	void (*main)(void *);
	int nr_cpus;
	/* Output: the init task's encoded Linux wait status. */
	int *wait_status;
	/* TSC frequency; zero when the guest calibrates it. */
	unsigned long counter_hz;
};

#endif /* _GFLUX_HOST_OPS_H */
