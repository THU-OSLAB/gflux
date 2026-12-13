#ifndef _ASM_GFLUX_HOST_OPS_H
#define _ASM_GFLUX_HOST_OPS_H

#include <gflux/linux/host_ops.h>
#include <linux/thread_info.h>

extern struct gflux_host_operations *gflux_ops;

#include <asm/current.h>
#include <asm/fpu.h>
#include <asm/processor.h>
#include <asm/smp.h>

/* Calls into the host process are bracketed by these; see kernel/process.c. */
bool gflux_host_code_enter(void);
void gflux_host_code_leave(bool entered);

void gflux_print(const char *str, unsigned int len);

#endif
