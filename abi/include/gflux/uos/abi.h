/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_ABI_H
#define _UAPI_GFLUX_ABI_H
#include "event.h"
#include "syscall.h"

#ifndef __ASSEMBLY__
#include <linux/types.h>
#endif

#define GFLUX_MAX_HOST_CPUS 16U
/* Existing host physical-address admission ceiling, including high PCI BARs. */
#define GFLUX_MAX_PHYS_BITS 46U

#define GFLUX_HOST_SYSCALL_TAG (1ULL << 63)
#define GFLUX_GATE_SUCCESS 0L
#define GFLUX_GATE_PERMISSION_DENIED (-1L)
#define GFLUX_GATE_INVALID_ARGUMENT (-22L)

#endif /* _UAPI_GFLUX_ABI_H */
