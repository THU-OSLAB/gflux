// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/rmap.h>
#include "mm/internal.h"
#include <asm/gflux-mmap-api.h>

int gflux_anon_vma_prepare(struct vm_area_struct *vma)
{
	return anon_vma_prepare(vma);
}
