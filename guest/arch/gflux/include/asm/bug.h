/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_BUG_H
#define _ASM_GFLUX_BUG_H

#include <linux/compiler.h>

#define HAVE_ARCH_BUG
void __noreturn gflux_bug_kill(void);

/*
 * The guest kernel runs at CPL3 and has no guest IDT for the x86 ud2 path.
 * The generic fallback would panic the whole sandbox. Kill the current guest
 * task instead, as an x86 oops does with panic_on_oops=0. Interrupt and NMI
 * contexts still panic.
 */
#define BUG() do {							\
	printk("BUG: failure at %s:%d/%s()!\n", __FILE__, __LINE__, __func__); \
	gflux_bug_kill();						\
} while (0)

#include <asm-generic/bug.h>

#endif /* _ASM_GFLUX_BUG_H */
