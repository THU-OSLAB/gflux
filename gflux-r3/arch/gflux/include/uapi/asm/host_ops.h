#ifndef _ASM_UAPI_GFLUX_HOST_OPS_H
#define _ASM_UAPI_GFLUX_HOST_OPS_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <asm/mpk.h>
#else
#include <stdbool.h>
#include <kernel/asm/mpk.h>
#endif

#define GFLUX_MEMORY_ADDR 0x700000000000

/*
 * page_alloc() uses the low bits to preserve the existing NUMA node encoding
 * and reserves upper bits for allocation-type flags.
 */
#define GFLUX_PAGE_ALLOC_NODE_MASK   0x0000ffffU
#define GFLUX_PAGE_ALLOC_DMA         0x00010000U
#define GFLUX_PAGE_ALLOC_STATIC_HUGE 0x00020000U

#define GFLUX_PAGE_ALLOC_MAKE_FLAGS(node, flags) \
	(((node) & GFLUX_PAGE_ALLOC_NODE_MASK) | (flags))
#define GFLUX_PAGE_ALLOC_NODE(flags) ((flags) & GFLUX_PAGE_ALLOC_NODE_MASK)
#define GFLUX_PAGE_ALLOC_IS_DMA(flags) ((flags) & GFLUX_PAGE_ALLOC_DMA)

/* Defined in {posix,nt}-host.c */
struct gflux_mutex;
struct gflux_sem;
typedef unsigned long gflux_thread_t;
struct gflux_timer_args {
	void (*fn)(int);
	int cpu;
	int oneshot;
};
struct gflux_spdk;

enum gflux_prot {
	GFLUX_PROT_NONE = 0,
	GFLUX_PROT_READ = 1,
	GFLUX_PROT_WRITE = 2,
	GFLUX_PROT_EXEC = 4,
};

/**
 * gflux_host_operations - host operations used by the Linux kernel
 *
 * These operations must be provided by a host library or by the application
 * itself.
 *
 * @print - optional operation that receives console messages
 *
 * @panic - called during a kernel panic
 *
 * @sem_alloc - allocate a host semaphore an initialize it to count
 * @sem_free - free a host semaphore
 * @sem_up - perform an up operation on the semaphore
 * @sem_down - perform a down operation on the semaphore
 *
 * @mutex_alloc - allocate and initialize a host mutex; the recursive parameter
 * determines if the mutex is recursive or not
 * @mutex_free - free a host mutex
 * @mutex_lock - acquire the mutex
 * @mutex_unlock - release the mutex
 *
 * @thread_create - create a new thread and run f(arg) in its context; returns a
 * thread handle or 0 if the thread could not be created
 * @thread_detach - on POSIX systems, free up resources held by
 * pthreads. Noop on Win32.
 * @thread_exit - terminates the current thread
 * @thread_join - wait for the given thread to terminate. Returns 0
 * for success, -1 otherwise
 * @thread_stack - get the thread stack base and size of the current thread
 * @thread_bind - bind the current thread to the given CPU (0 <= cpu < ncpus)
 *
 * @mem_alloc - allocate memory
 * @mem_free - free memory
 * @page_alloc - allocate page aligned memory
 * @page_free - free memory allocated by page_alloc
 *
 * @timer_alloc - allocate a host timer that runs fn() when the timer
 * fires.
 * @timer_free - disarms and free the timer
 * @timer_set_oneshot - arm the timer to fire once, after delta ns.
 *
 * @ioremap - searches for an I/O memory region identified by addr and size and
 * returns a pointer to the start of the address range that can be used by
 * iomem_access
 * @iomem_acess - reads or writes to and I/O memory region; addr must be in the
 * range returned by ioremap
 *
 * @gettid - returns the host thread id of the caller, which need not
 * be the same as the handle returned by thread_create
 * @getcpu - returns the physical CPU number of the caller
 *
 * @uintr_register_ipi - register a UINTR handler for the given CPU and vector
 *
 * @rewrite_exec - rewrite and validate private, writable, NX bytes prepared
 * by the LibOS MM caller before granting application execution permission.
 * @invalidate_exec - discard rewrite records; when restore is requested, the
 * caller must first make the range writable. The backend never changes VMAs.
 */
struct gflux_host_operations {
	void (*print)(const char *str, int len);
	void (*panic)(void);
	void (*debug)(char *fmt, ...);

	struct gflux_sem *(*sem_alloc)(int count);
	void (*sem_free)(struct gflux_sem *sem);
	void (*sem_up)(struct gflux_sem *sem);
	void (*sem_down)(struct gflux_sem *sem);

	struct gflux_mutex *(*mutex_alloc)(int recursive);
	void (*mutex_free)(struct gflux_mutex *mutex);
	void (*mutex_lock)(struct gflux_mutex *mutex);
	void (*mutex_unlock)(struct gflux_mutex *mutex);

	gflux_thread_t (*thread_create)(void (*f)(void *), void *arg,
				       char *name);
	void (*thread_detach)(void);
	void (*thread_exit)(void);
	void (*thread_longjmp)(int cpu);
	int (*thread_join)(gflux_thread_t tid);
	gflux_thread_t (*thread_self)(void);
	int (*thread_equal)(gflux_thread_t a, gflux_thread_t b);
	void *(*thread_stack)(unsigned long *size);
	int (*thread_bind)(int cpu);

	void *(*mem_alloc)(unsigned long);
	void (*mem_free)(void *);
	void *(*page_alloc)(void *hint, unsigned long size, unsigned long align,
			    int flags);
	void (*page_free)(void *addr, unsigned long size);
	int (*page_handle)(void *addr);

	void *(*va_to_pa)(void *addr);

	unsigned long long (*time)(void);

	void *(*timer_alloc)(struct gflux_timer_args *args);
	int (*timer_set_oneshot)(void *timer, unsigned long delta);
	void (*timer_free)(void *timer);

	void *(*ioremap)(long addr, int size);
	int (*iomem_access)(const volatile void *addr, void *val, int size,
			    int write);

	long (*gettid)(void);
	int (*getcpu)(void);

	void (*yield)(void);

	int (*uintr_register_ipi)(int cpu, int vector);

	/* Caller holds the owning mm's host_rewrite_state_mutex. */
	int (*handle_mpk_fault)(int sig, void *ucontext,
				struct gflux_mpk_cmp64 *cmp);
	int (*rewrite_exec)(void *addr, unsigned long len);
	int (*invalidate_exec)(void *addr, unsigned long len, bool restore);
};

struct gflux_host_info {
	const char *elf_interpreter;
	unsigned long hwcap, hwcap2;
	struct gflux_host_operations *ops;
#ifdef CONFIG_GFLUX_SPDK
	struct gflux_spdk *spdk;
#endif
	struct gflux_uipi_pcpu *uipi;
	void (*main)(void *);
	unsigned long *fsbases;
	int max_cpus;
	int nr_cpus;
};

struct gflux_rodata {
	void *syscall_fast;
	void *syscall;
	void *syscall_rewrite;
	void *syscall_sigreturn_nostack;
} __attribute__((__aligned__(4096)));

#define GFLUX_RODATA_ADDR 0x100000
#define GFLUX_RODATA_HEADER_SIZE 4096

extern int gflux_host_dev_fd;

#endif
