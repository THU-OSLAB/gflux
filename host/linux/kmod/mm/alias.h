/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ALIAS_INTERNAL_H
#define _GFLUX_ALIAS_INTERNAL_H

#include "lifecycle.h"

struct gflux_alias_source {
	struct page *page;
	struct xarray *registry;
	refcount_t refs;
	bool written;
};

struct gflux_app_view *gflux_app_read_begin(struct gflux_mm_ctx *ctx, unsigned long start,
					  unsigned long end, unsigned long *seq);
void gflux_app_revoke_locked(struct mm_struct *mm, unsigned long start, unsigned long end);
void gflux_app_limit_locked(struct mm_struct *mm, unsigned long addr,
			   bool executable, bool writable);
int gflux_app_project(struct gflux_app_view *view, unsigned long seq,
		     struct vm_area_struct *trusted, unsigned long addr,
		     struct gflux_alias_source *source, bool executable, bool writable);
void gflux_alias_source_put(struct gflux_alias_source *source);

#endif
