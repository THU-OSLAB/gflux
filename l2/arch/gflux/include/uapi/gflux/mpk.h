/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_MPK_H
#define _UAPI_ASM_GFLUX_MPK_H

#define GFLUX_MPK_KERNEL_PKEY 0
#define GFLUX_MPK_APP_PKEY 1
#define GFLUX_MPK_SHARED_PKEY 2

#define GFLUX_MPK_KERNEL_PKRU 0

/*
 * key 0: no access, key 1: read/write, key 2: read-only.
 * Unused keys are disabled as well.
 */
#define GFLUX_MPK_APP_PKRU 0xffffffe3

#endif /* _UAPI_ASM_GFLUX_MPK_H */
