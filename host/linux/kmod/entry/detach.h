/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ENTRY_DETACH_H
#define _GFLUX_ENTRY_DETACH_H

#include "entry/frame.h"
#include "vcpu.h"

#define DT_VCPU        0
#define DT_STATE       8
#define DT_SP          16
#define DT_STACK       24
#define DT_SP0         32
#define DT_IST         40
#define DT_TSS         72
#define DT_HOST_GS     80
#define DT_SAVE_SP     1280
#define DT_RSP0        2048
#define DT_TSS_IST     36
#define DT_LANDING     0x780000000000
#define DT_RESUME      (DT_LANDING + 2)
#define ST_HOST_SP     1048

#ifndef __ASSEMBLY__
#include <asm/desc.h>

struct gflux_detach_cpu {
	struct gflux_vcpu *vcpu;
	struct gflux_thread_state *state;
	unsigned long sp, stack, sp0, ist[4];
	struct x86_hw_tss *tss;
	unsigned long host_gs;
	struct desc_ptr gdt;
};

DECLARE_PER_CPU(struct gflux_detach_cpu, gflux_detach_cpu);
int gflux_detach_init(void);
void gflux_detach_exit(void);
void gflux_detach_load(struct gflux_vcpu *vcpu);
void gflux_detach_unload(void);
int gflux_stack_register(struct gflux_vcpu *vcpu);
struct file *gflux_landing_create(void);
int gflux_landing_map(struct gflux_mm_ctx *ctx);
int gflux_run(struct file *file);
int gflux_leave(struct file *file);
bool gflux_detach_trap(struct gflux_vcpu *vcpu, struct gflux_trap_frame *frame,
		       unsigned long address);
#endif
#endif
