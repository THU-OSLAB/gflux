/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_X86_HOST_CPU_H
#define _ASM_GFLUX_X86_HOST_CPU_H
long gflux_host_set_tsc(unsigned int mode);
long gflux_host_iopl(unsigned int level);
long gflux_host_ioperm(unsigned long from, unsigned long nr, int enable);
#endif
