/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_RUNTIME_HOST_H
#define _FLUX_RUNTIME_HOST_H

#include <flux/host/ops.h>

/* Selected by the host/ISA include path, never by compiler OS macros. */
#include <flux_host/arch.h>

int flux_host_rodata_init(void);

#endif /* _FLUX_RUNTIME_HOST_H */
