/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_EXCEPTION_H
#define _UAPI_ASM_GFLUX_EXCEPTION_H

#include <linux/types.h>

#define GFLUX_TRAP_DE 0U
#define GFLUX_TRAP_DB 1U
#define GFLUX_TRAP_BP 3U
#define GFLUX_TRAP_OF 4U
#define GFLUX_TRAP_UD 6U
#define GFLUX_TRAP_TS 10U
#define GFLUX_TRAP_NP 11U
#define GFLUX_TRAP_SS 12U
#define GFLUX_TRAP_GP 13U
#define GFLUX_TRAP_PF 14U
#define GFLUX_TRAP_MF 16U
#define GFLUX_TRAP_AC 17U
#define GFLUX_TRAP_XM 19U
/* Host software dispatch of an unrewritten native application SYSCALL. */
#define GFLUX_TRAP_SYSCALL 0x100U

#define GFLUX_PF_PRESENT (1UL << 0)
#define GFLUX_PF_WRITE (1UL << 1)
#define GFLUX_PF_USER (1UL << 2)
#define GFLUX_PF_RESERVED (1UL << 3)
#define GFLUX_PF_INSTRUCTION (1UL << 4)
#define GFLUX_PF_PKEY (1UL << 5)

/* Snapshot from r0, independent of the Linux application signal-frame ABI. */
struct gflux_exception {
	__u64 vector;
	__u64 address;
	__u64 error;
};

#endif
