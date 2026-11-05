/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_UPF_FAULT_H
#define _ASM_FLUX_UPF_FAULT_H

#include <linux/mm_types.h>

/* Return FALLBACK with all locks retained when generic Linux MM is required. */
vm_fault_t flux_upf_anon_write_fault(struct vm_area_struct *vma,
				    unsigned long address, unsigned int flags);

#endif
