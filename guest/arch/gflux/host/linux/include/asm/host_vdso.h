/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_VDSO_H
#define _ASM_GFLUX_HOST_VDSO_H

#include <asm/host_mm.h>
#include <asm/host_ops.h>

static inline int gflux_vdso_unmapped_area(unsigned long len, unsigned long *base)
{
	*base = get_unmapped_area(NULL, 0, len, 0, 0);
	if (IS_ERR_VALUE(*base))
		return (long)*base;
	return gflux_host_mm_reserve_alias_range(*base, len, false);
}

#endif /* _ASM_GFLUX_HOST_VDSO_H */
