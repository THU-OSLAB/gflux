/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_VDSO_H
#define _ASM_GFLUX_VDSO_H

#ifndef __ASSEMBLY__
struct mm_struct;
struct page;
bool gflux_vdso_exec_page(const struct page *page);
bool gflux_vdso_shared_page(const struct page *page);

void gflux_vdso_init(void);
int gflux_map_vdso(struct mm_struct *mm);
int gflux_vdso_unmapped_area(unsigned long len, unsigned long *base);
#endif

#endif
