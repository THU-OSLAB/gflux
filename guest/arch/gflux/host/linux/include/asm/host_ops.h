#ifndef _ASM_GFLUX_HOST_OPS_H
#define _ASM_GFLUX_HOST_OPS_H

#include <gflux/linux/host_ops.h>
#include <linux/thread_info.h>

extern struct gflux_host_operations *gflux_ops;
extern unsigned long *gflux_host_fsbases;

#define GFLUX_CLONE_FLAGS                                                    \
	(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_THREAD | CLONE_SIGHAND | \
	 SIGCHLD)

#include <asm/current.h>
#include <asm/processor.h>
#include <asm/smp.h>

struct task_struct;
void gflux_fpu_save(struct task_struct *task);

/* Host process code may use the vector registers. */
static __always_inline void gflux_ops_print(const char *str, int len)
{
	gflux_fpu_save(current);
	gflux_ops->print(str, len);
}

static __always_inline void gflux_ops_panic(void)
{
	gflux_ops->panic();
}

static __always_inline void *gflux_ops_mem_alloc(unsigned long size)
{
	gflux_fpu_save(current);
	return gflux_ops->mem_alloc(size);
}

static __always_inline void *gflux_ops_page_alloc(void *hint, unsigned long size,
						  unsigned long align, int flags)
{
	gflux_fpu_save(current);
	return gflux_ops->page_alloc(hint, size, align, flags);
}

#endif
