/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_RUNTIME_H
#define _UAPI_GFLUX_RUNTIME_H

/* Per-mm application-readable call-gate/return header; guest owns its layout. */
#define GFLUX_RUNTIME_HEADER_ADDR 0x100000UL
#define GFLUX_RUNTIME_HEADER_BYTES 4096UL

#endif
