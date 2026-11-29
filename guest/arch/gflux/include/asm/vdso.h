/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_VDSO_H
#define _ASM_GFLUX_VDSO_H

#ifdef CONFIG_GFLUX_HOST_LINUX
#define GFLUX_VVAR_PAGES 2

#ifndef __ASSEMBLY__
struct mm_struct;
struct vdso_data;

extern struct vdso_data *gflux_vdso_data;
void gflux_vdso_init(void);
int gflux_map_vdso(struct mm_struct *mm);
#endif
#else
#define GFLUX_VVAR_PAGES 2

#ifndef __ASSEMBLY__
struct mm_struct;
struct vdso_data;
struct page;
bool gflux_vdso_exec_page(const struct page *page);
bool gflux_vdso_shared_page(const struct page *page);

extern struct vdso_data *gflux_vdso_data;
void gflux_vdso_init(void);
int gflux_map_vdso(struct mm_struct *mm);
#endif
#endif

#endif
