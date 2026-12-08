/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_GUEST_IMAGE_H
#define _GFLUX_LINUX_GUEST_IMAGE_H

#include <linux/types.h>
#include <gflux/linux/switcher.h>

#define GFLUX_GUEST_IMAGE_MAGIC 0x47464e31U
#define GFLUX_GUEST_IMAGE_VERSION 3
#define GFLUX_GUEST_IMAGE_X86 1
#define GFLUX_GUEST_IMAGE_SMP 8U
#define GFLUX_GUEST_IMAGE_POSIX_USER_RETURN 256U

struct gflux_guest_image_description {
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
	__u32 signal_slots;
	__u32 reserved;
};

/* Fixed layout; optional features use NULL instead of removing members. */
struct gflux_guest_image_host {
	const char *interpreter;
	unsigned long hwcap;
	unsigned long hwcap2;
	const void *operations;
	void *reserved;
	void (*main)(void *);
	int possible_cpus;
	int cpus;
	int *wait_status;
	unsigned long counter_hz;
};

const struct gflux_guest_image_description *gflux_guest_image_describe(void);
int gflux_guest_image_start(const struct gflux_guest_image_host *host, const char *command_line);

struct gflux_host_info;

/**
 * gflux_start_kernel - starts the kernel
 *
 * @host - host information including host operations
 * @cmd_line - format for command line string that is going to be used to
 * generate the Linux kernel command line
 */
extern void gflux_start_kernel(struct gflux_host_info *host, const char *cmd_line,
			      ...);

#ifdef CONFIG_GFLUX_SMP
/**
 * gflux_start_kernel_secondary - starts the kernel on a secondary CPU
 *
 * This function will wait for the primary CPU to finish initializing.
 *
 * @cpu - CPU number to start
 */
extern void gflux_start_kernel_secondary(int cpu);
#endif


/**
 * gflux_syscall_env - entry point for syscalls from user space already on kernel
 * stack without stack switch. This function is mainly intended for gflux initialization.
 * Argument is passed in the standard Linux x86_64 function calling convention:
 *
 * rdi: syscall number;
 * rsi, rdx, rcx, r8, r9, 0x8(rsp): args 1~6.
 *
 * Return: syscall return value.
 */
extern long gflux_syscall_env(int nr, long arg1, long arg2, long arg3, long arg4,
			     long arg5, long arg6);

/**
 * gflux_signal_handler - delivers host signal to gflux
 *
 * @sig: signal number
 * @info: siginfo_t pointer
 * @ucontext: ucontext_t pointer
 *
 * Runs on the host thread that received the signal, with whatever FS base the
 * interrupted code had loaded; the guest finds its CPU through GS.
 */
/* Return positive for a handled trap. */
extern int gflux_signal_handler(int sig, void *info, void *ucontext);

extern long gflux_kernel_exec(const char *path, char **argv, char **envp);

/**
 * gflux_kmalloc - allocate kernel memory
 *
 * @size: allocation size in bytes
 *
 * Return: pointer to allocated memory, or NULL on failure.
 */
extern void *gflux_kmalloc(unsigned long size);

/**
 * gflux_kfree - free kernel memory allocated by gflux_kmalloc
 *
 * @addr: pointer to memory to free
 */
extern void gflux_kfree(const void *addr);

/**
 * gflux_is_kernel_memory - check if a pointer is in kernel memory
 *
 * @ptr: pointer to check
 *
 * Return: 1 if pointer is in kernel memory, 0 otherwise.
 */
extern int gflux_is_kernel_memory(const void *ptr);

typedef enum {
	GFLUX_IPI_RESCHED = 0,
	GFLUX_IPI_CALLFUNC,
	GFLUX_IPI_TICKBC,
	GFLUX_IPI_SHUTDOWN,
	GFLUX_IPI_TLB,
	GFLUX_IPI_LAST,
	GFLUX_IPI_NR = GFLUX_IPI_LAST
} gflux_ipi_type;


#define GFLUX_FD_OFFSET (512)

#endif
