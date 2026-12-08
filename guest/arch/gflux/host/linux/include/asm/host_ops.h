#ifndef _ASM_GFLUX_HOST_OPS_H
#define _ASM_GFLUX_HOST_OPS_H

#include <gflux/linux/host_ops.h>
#include <linux/thread_info.h>

extern struct gflux_host_operations *gflux_ops;

#define GFLUX_CLONE_FLAGS                                                    \
	(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_THREAD | CLONE_SIGHAND | \
	 SIGCHLD)

#include <asm/current.h>
#include <asm/processor.h>
#include <asm/smp.h>

struct task_struct;
void gflux_fpu_save(struct task_struct *task);

/* Calls into the host process are bracketed by these; see kernel/process.c. */
bool gflux_host_code_enter(void);
void gflux_host_code_leave(bool entered);

/* Host process code may use the vector registers. */
static __always_inline void gflux_ops_print(const char *str, int len)
{
	bool entered;

	gflux_fpu_save(current);
	entered = gflux_host_code_enter();
	gflux_ops->print(str, len);
	gflux_host_code_leave(entered);
}

static __always_inline void gflux_ops_panic(void)
{
	gflux_host_code_enter();
	gflux_ops->panic();
}

static __always_inline void *gflux_ops_mem_alloc(unsigned long size)
{
	bool entered;
	void *ret;

	gflux_fpu_save(current);
	entered = gflux_host_code_enter();
	ret = gflux_ops->mem_alloc(size);
	gflux_host_code_leave(entered);
	return ret;
}

static __always_inline void *gflux_ops_page_alloc(void *hint, unsigned long size,
						  unsigned long align, int flags)
{
	bool entered;
	void *ret;

	gflux_fpu_save(current);
	entered = gflux_host_code_enter();
	ret = gflux_ops->page_alloc(hint, size, align, flags);
	gflux_host_code_leave(entered);
	return ret;
}

#endif
