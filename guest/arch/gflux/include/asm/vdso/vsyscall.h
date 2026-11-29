/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_GFLUX_VDSO_VSYSCALL_H
#define __ASM_GFLUX_VDSO_VSYSCALL_H

#include <asm/vdso.h>

#ifdef CONFIG_GFLUX_HOST_LINUX
#define GFLUX_VDSO_KERNEL_DATA gflux_vdso_data
#else
#define GFLUX_VDSO_KERNEL_DATA gflux_vdso_data
#endif
#include <asm-generic/vdso/vsyscall.h>

#endif
