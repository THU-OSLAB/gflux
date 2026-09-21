/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_IOPORT_H
#define _ASM_GFLUX_IOPORT_H

#include <linux/signal.h>

struct insn;
struct task_struct;
struct pt_regs;
struct gflux_exception;

#ifdef CONFIG_GFLUX_MPK
bool gflux_io_is_insn(const struct insn *insn);
bool gflux_io_handle(int *sig, siginfo_t *si, struct pt_regs *regs,
		     struct gflux_exception *exception, const struct insn *insn);
bool gflux_io_exception(int *sig, siginfo_t *si, struct pt_regs *regs,
			struct gflux_exception *exception);
void gflux_io_bitmap_share(struct task_struct *task);
void gflux_io_bitmap_exit(struct task_struct *task);
#endif

#endif
