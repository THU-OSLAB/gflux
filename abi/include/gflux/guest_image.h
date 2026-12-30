/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_GUEST_IMAGE_H
#define _GFLUX_LINUX_GUEST_IMAGE_H

#include <linux/types.h>
#include <gflux/switcher.h>

#define GFLUX_GUEST_IMAGE_MAGIC 0x47464e31U
#define GFLUX_GUEST_IMAGE_VERSION 11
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
	__u64 physical_base;
	__u32 signal_slots;
	__u32 reserved;
};

struct io_uring_params;

/* Shared by all CPUs. Pointers and file descriptors are borrowed until
 * all calls to start have returned. Only the init task writes wait_status.
 */
struct gflux_host_info {
	const char *interpreter;
	unsigned long hwcap, hwcap2;
	void (*main)(void *);
	void *argument;
	int *wait_status;
	unsigned int cpus;
	int diagnostics_fd;
	int control_fd;
	/* Sole control device, opened by the host before confinement. */
	int device_fd;
	/* Borrowed restricted ring, or -1 and NULL if unavailable. */
	int io_fd;
	const struct io_uring_params *io_params;
};

/* The ELF entry returns this table before the guest boots. */
struct gflux_guest_exports {
	struct gflux_guest_image_description description;
	int (*start)(const struct gflux_host_info *, const char *, unsigned int);
	long (*syscall)(int, long, long, long, long, long, long);
	long (*exec)(const char *, char **, char **);
	int (*signal)(int, void *, void *);
};

_Static_assert(sizeof(struct gflux_guest_image_description) == 40,
	       "gflux_guest_image_description size");
_Static_assert(sizeof(struct gflux_host_info) == 80, "gflux_host_info size");
_Static_assert(sizeof(struct gflux_guest_exports) == 72, "gflux_guest_exports size");

const struct gflux_guest_exports *gflux_guest_exports(void);
int gflux_guest_image_start(const struct gflux_host_info *host, const char *cmd_line,
			    unsigned int cpu);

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

enum {
	GFLUX_IPI_RESCHED,
	GFLUX_IPI_CALLFUNC,
	GFLUX_IPI_TICKBC,
	GFLUX_IPI_SHUTDOWN,
	GFLUX_IPI_NR,
};

#endif
