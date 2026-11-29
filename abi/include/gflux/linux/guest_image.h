/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_GUEST_IMAGE_H
#define _GFLUX_LINUX_GUEST_IMAGE_H

#include <linux/types.h>

#define GFLUX_NATIVE_MAGIC 0x47464e31U
#define GFLUX_NATIVE_VERSION 1
#define GFLUX_NATIVE_X86 1
#define GFLUX_NATIVE_SMP 8U
#define GFLUX_NATIVE_POSIX_USER_RETURN 256U

struct gflux_native_description {
	__u32 magic;
	__u16 version;
	__u16 arch;
	__u32 bytes;
	__u32 features;
	__u32 max_cpus;
	__u32 host_bytes;
	__u32 ops_bytes;
	__u32 irq_bytes;
	__u64 physical_base;
	__u64 rodata_address;
	__u64 return_address;
	__u64 return_bytes;
	__u32 signal_slots;
	__u32 reserved;
};

/* Fixed layout; optional features use NULL instead of removing members. */
struct gflux_native_host {
	const char *interpreter;
	unsigned long hwcap;
	unsigned long hwcap2;
	const void *operations;
	int *irq_endpoints;
	void (*main)(void *);
	unsigned long *fsbases;
	int possible_cpus;
	int cpus;
	int *wait_status;
	unsigned long counter_hz;
};

const struct gflux_native_description *gflux_native_describe(void);
int gflux_native_start(const struct gflux_native_host *host, const char *command_line);

struct flux_host_info;

/**
 * flux_start_kernel - starts the kernel
 *
 * @host - host information including host operations
 * @cmd_line - format for command line string that is going to be used to
 * generate the Linux kernel command line
 */
extern void flux_start_kernel(struct flux_host_info *host, const char *cmd_line,
			      ...);

#ifdef CONFIG_GFLUX_SMP
/**
 * flux_start_kernel_secondary - starts the kernel on a secondary CPU
 *
 * This function will wait for the primary CPU to finish initializing.
 *
 * @cpu - CPU number to start
 */
extern void flux_start_kernel_secondary(int cpu);
#endif


/**
 * flux_syscall - entry point for syscalls from user space. This function
 * includes the shim layer that distinguishes between Flux-handled and
 * host-handled syscalls. Argument is passed in the standard Linux x86_64
 * syscall calling convention:
 *
 * rax: syscall number;
 * rdi, rsi, rdx, r10, r8, r9: args 1~6.
 *
 * Return: syscall return value.
 */
extern long flux_syscall(void);

/**
 * flux_syscall_dispatch - select the fast or full-context syscall entry
 *
 * Arguments use the standard Linux x86_64 syscall calling convention.
 */
extern long flux_syscall_dispatch(void);

/**
 * flux_syscall_sigreturn_nostack - rt_sigreturn entry for a restorer that
 * cannot push a synthetic return address onto a read-only signal stack
 *
 * Arguments use the standard Linux x86-64 syscall calling convention.
 */
extern long flux_syscall_sigreturn_nostack(void);

/**
 * flux_syscall_env - entry point for syscalls from user space already on kernel
 * stack without stack switch. This function is mainly intended for Flux initialization.
 * Argument is passed in the standard Linux x86_64 function calling convention:
 *
 * rdi: syscall number;
 * rsi, rdx, rcx, r8, r9, 0x8(rsp): args 1~6.
 *
 * Return: syscall return value.
 */
extern long flux_syscall_env(int nr, long arg1, long arg2, long arg3, long arg4,
			     long arg5, long arg6);

/**
 * flux_syscall_fast - entry point for syscalls from user space without restoring
 * registers. This function is mainly intended for fast syscall paths. Argument is
 * passed in the standard Linux x86_64 function callingconvention:
 *
 * rdi: syscall number;
 * rsi, rdx, rcx, r8, r9, 0x8(rsp): args 1~6;
 *
 * Return: syscall return value.
 */
extern long flux_syscall_fast(long nr, long arg1, long arg2, long arg3,
			      long arg4, long arg5, long arg6);

/**
 * flux_signal_handler - delivers host signal to Flux
 *
 * @sig: signal number
 * @info: siginfo_t pointer
 * @ucontext: ucontext_t pointer
 * @flux_cpu: registered Flux CPU receiving the host signal
 */
/* Return positive for a handled trap. */
extern int flux_signal_handler(int sig, void *info, void *ucontext,
				int flux_cpu);

extern long flux_kernel_exec(const char *path, char **argv, char **envp);

/**
 * flux_sys_mmap - map through guest Linux MM and executable-byte policy
 *
 * @addr: memory address
 * @len: memory length
 * @prot: protection flags
 * @flags: flags
 * @fd: file descriptor
 * @off: offset
 *
 * Return: mmap return value.
 */
extern long flux_sys_mmap(unsigned long addr, unsigned long len,
			  unsigned long prot, unsigned long flags,
			  unsigned long fd, unsigned long off);

/**
 * flux_kmalloc - allocate kernel memory
 *
 * @size: allocation size in bytes
 *
 * Return: pointer to allocated memory, or NULL on failure.
 */
extern void *flux_kmalloc(unsigned long size);

/**
 * flux_kfree - free kernel memory allocated by flux_kmalloc
 *
 * @addr: pointer to memory to free
 */
extern void flux_kfree(const void *addr);

/**
 * flux_is_kernel_memory - check if a pointer is in kernel memory
 *
 * @ptr: pointer to check
 *
 * Return: 1 if pointer is in kernel memory, 0 otherwise.
 */
extern int flux_is_kernel_memory(const void *ptr);

typedef enum {
	FLUX_IPI_RESCHED = 0,
	FLUX_IPI_CALLFUNC,
	FLUX_IPI_TICKBC,
	FLUX_IPI_SHUTDOWN,
	FLUX_IPI_TLB,
	FLUX_IPI_LAST,
	FLUX_IPI_NR = FLUX_IPI_LAST
} flux_ipi_type;

/**
 * flux_irq_entry - IRQ entry point used by the worker signal handler.
 */
extern void flux_irq_entry(void);
extern void flux_irq_stack(void);

enum {
	FLUX_IRQ_VECTOR_TIMER = 1,
	FLUX_IRQ_VECTOR_SIGNAL = 2,
	/* must be the last vector! */
	FLUX_IRQ_VECTOR_IPI = 3,
	/* more IPI vectors... */
};

#define FLUX_IRQ_VEC_IPI_BASE FLUX_IRQ_VECTOR_IPI

#define FLUX_FD_OFFSET (512)

#endif
