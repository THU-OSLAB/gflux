/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_SYSCALL_H
#define _GFLUX_SYSCALL_H

int gflux_syscall_init(void);
/* Install and restore with IRQs off, on the CPU executing the host thread. */
void gflux_syscall_load(void);
void gflux_syscall_restore(void);

#endif
