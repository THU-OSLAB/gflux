/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_EXEC_IMAGE_H
#define _ASM_GFLUX_EXEC_IMAGE_H

#include <linux/types.h>
struct page;
struct vm_area_struct;

#ifdef CONFIG_GFLUX_EXEC_IMAGE
int gflux_exec_image_publish(unsigned long start, unsigned long length);
void gflux_exec_image_restore_file(unsigned long start, unsigned long length);
bool gflux_exec_image_admitted(struct page *page, unsigned long address);
bool gflux_exec_image_read(struct vm_area_struct *vma, unsigned long address,
			   void *bytes, size_t length);
#else
static inline int gflux_exec_image_publish(unsigned long start, unsigned long length) { return 0; }
static inline void gflux_exec_image_restore_file(unsigned long start, unsigned long length) { }
static inline bool gflux_exec_image_admitted(struct page *page, unsigned long address) { return false; }
static inline bool gflux_exec_image_read(struct vm_area_struct *vma, unsigned long address,
					void *bytes, size_t length) { return false; }
#endif
#endif
