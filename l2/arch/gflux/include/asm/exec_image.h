/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_EXEC_IMAGE_H
#define _ASM_GFLUX_EXEC_IMAGE_H

#include <linux/types.h>
#include <linux/errno.h>
struct page;
struct vm_area_struct;

#ifdef CONFIG_GFLUX_EXEC_IMAGE
/* 1 = published, 0 = fall back, negative = abort the fresh mapping. */
int gflux_exec_image_prepare(unsigned long start, unsigned long length);
int gflux_exec_image_prepare_exec(unsigned long start, unsigned long length);
int gflux_exec_image_register(unsigned long fd);
void gflux_exec_image_restore_file(unsigned long start, unsigned long length);
bool gflux_exec_image_admitted(struct page *page, unsigned long address);
bool gflux_exec_image_read(struct vm_area_struct *vma, unsigned long address,
			   void *bytes, size_t length);
#else
static inline int gflux_exec_image_prepare(unsigned long start, unsigned long length) { return 0; }
static inline int gflux_exec_image_prepare_exec(unsigned long start, unsigned long length) { return 0; }
static inline int gflux_exec_image_register(unsigned long fd) { return -EOPNOTSUPP; }
static inline void gflux_exec_image_restore_file(unsigned long start, unsigned long length) { }
static inline bool gflux_exec_image_admitted(struct page *page, unsigned long address) { return false; }
static inline bool gflux_exec_image_read(struct vm_area_struct *vma, unsigned long address,
					void *bytes, size_t length) { return false; }
#endif
#endif
