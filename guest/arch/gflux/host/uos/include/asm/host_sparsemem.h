/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_SPARSEMEM_H
#define _ASM_GFLUX_HOST_SPARSEMEM_H

#include <gflux/uos/abi.h>

#ifdef CONFIG_SPARSEMEM
/* Keep 256-MiB sections for the supported MAX_ORDER=16 allocations.
 * With SPARSEMEM_EXTREME, size the root directory for the existing host
 * admission ceiling instead of the inherited 57-bit address space, which
 * otherwise costs 16 MiB per guest regardless of its online RAM size.
 * No Linux subsystem, allocation order or application interface is removed.
 */
#define MAX_PHYSMEM_BITS GFLUX_MAX_PHYS_BITS

#endif /* CONFIG_SPARSEMEM */

#endif /* _ASM_GFLUX_HOST_SPARSEMEM_H */
