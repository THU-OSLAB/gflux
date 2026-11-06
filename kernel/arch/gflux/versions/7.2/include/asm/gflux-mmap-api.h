/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MMAP_API_H
#define _ASM_GFLUX_MMAP_API_H
struct vm_area_struct;
#define GFLUX_UNMAPPED_AREA_ARGS(file_arg) \
	struct file *file_arg, unsigned long addr, unsigned long len, \
	unsigned long pgoff, unsigned long flags, vm_flags_t gflux_vm_flags
int gflux_anon_vma_prepare(struct vm_area_struct *vma);
#endif
