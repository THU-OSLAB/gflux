/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_X86_HOST_CPU_H
#define _ASM_FLUX_X86_HOST_CPU_H
long flux_host_set_tsc(unsigned int mode);
long flux_host_iopl(unsigned int level);
long flux_host_ioperm(unsigned long from, unsigned long nr, int enable);
#endif
