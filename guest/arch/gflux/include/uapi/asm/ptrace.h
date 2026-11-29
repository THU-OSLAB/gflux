/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_PTRACE_H
#define _UAPI_ASM_GFLUX_PTRACE_H

/* Standard x86-64 request numbers; unsupported requests still return EIO. */
#define PTRACE_GETREGS 12
#define PTRACE_SETREGS 13
#define PTRACE_SYSEMU 31
#define PTRACE_SYSEMU_SINGLESTEP 32

#endif
