/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_X86_SIGNAL_REGS_H
#define _GFLUX_X86_SIGNAL_REGS_H

#include <linux/string.h>
#include <asm/ptrace.h>
#include <asm/signal.h>
#include <uapi/asm-generic/ucontext.h>

static inline void gflux_regs_from_signal(struct pt_regs *regs, const struct sigcontext *sc,
					 bool user)
{
	memset(regs, 0, sizeof(*regs));
#define REG(field) regs->field = sc->field
	REG(r8); REG(r9); REG(r10); REG(r11); REG(r12); REG(r13);
	REG(r14); REG(r15); REG(ax); REG(bx); REG(cx); REG(dx);
	REG(si); REG(di); REG(bp); REG(sp); REG(ip); REG(flags);
#undef REG
	regs->umode = user;
	regs->orig_ax = -1;
}

static inline void gflux_regs_to_signal(struct sigcontext *sc, const struct pt_regs *regs)
{
#define REG(field) sc->field = regs->field
	REG(r8); REG(r9); REG(r10); REG(r11); REG(r12); REG(r13);
	REG(r14); REG(r15); REG(ax); REG(bx); REG(cx); REG(dx);
	REG(si); REG(di); REG(bp); REG(sp); REG(ip);
#undef REG
	/* gflux's software umode bit is not an architectural RFLAGS bit. */
	sc->flags = regs->eflags;
}

#endif
