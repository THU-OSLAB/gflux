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

/* Guest interrupts are never delivered while host process code runs. */
static __always_inline void gflux_ops_print(const char *str, int len)
{
	gflux_ops->print(str, len);
}

static __always_inline void gflux_ops_panic(void)
{
	gflux_ops->panic();
}

static __always_inline void *gflux_ops_mem_alloc(unsigned long size)
{
	return gflux_ops->mem_alloc(size);
}

static __always_inline void *gflux_ops_page_alloc(void *hint, unsigned long size,
						  unsigned long align, int flags)
{
	return gflux_ops->page_alloc(hint, size, align, flags);
}

#endif
