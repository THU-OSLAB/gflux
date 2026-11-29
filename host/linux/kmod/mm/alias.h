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

struct gflux_projection;

struct gflux_alias_mm {
	struct list_head node;
	struct mm_struct *mm;
	struct xarray aliases;
	struct gflux_projection *projection;
	unsigned int gate_refs;
	bool released;
};

/* All target-index operations require gflux_alias_mm_lock(mm). */
struct gflux_alias_mm *gflux_alias_mm_find_locked(struct gflux_mm_ctx *ctx,
						struct mm_struct *mm);
struct gflux_alias_mm *gflux_alias_mm_get_locked(struct gflux_mm_ctx *ctx,
					       struct mm_struct *mm, gfp_t gfp);
struct gflux_app_view *gflux_app_read_begin(struct gflux_mm_ctx *ctx, unsigned long start,
					  unsigned long end, unsigned long *seq);
void gflux_app_revoke_locked(struct mm_struct *mm, unsigned long start, unsigned long end);
void gflux_app_limit_locked(struct mm_struct *mm, unsigned long addr,
			   bool executable, bool writable);
int gflux_app_project(struct gflux_app_view *view, unsigned long seq,
		     struct vm_area_struct *trusted, unsigned long addr,
		     struct gflux_alias_source *source, bool executable, bool writable);
void gflux_alias_source_put(struct gflux_alias_source *source);
struct gflux_alias_source *gflux_alias_source_take(struct gflux_mm_ctx *ctx,
					       struct page *page, gfp_t gfp);
int gflux_alias_track_source_locked(struct gflux_mm_ctx *ctx,
				   struct mm_struct *mm, unsigned long addr,
				   struct gflux_alias_source *source, gfp_t gfp,
				   struct gflux_alias_source **old_source);
int gflux_alias_install_pfn_locked(struct gflux_mm_ctx *ctx,
				  struct vm_area_struct *vma, unsigned long uva,
				  unsigned long pfn,
				  const struct gflux_alias_args *a,
				  bool *alias_absent, bool *app_writable);
void gflux_alias_restore_source_locked(struct gflux_mm_ctx *ctx,
				      struct mm_struct *mm, unsigned long addr,
				      struct gflux_alias_source *old_source);
void gflux_projection_mm_release(struct gflux_alias_mm *alias_mm);
void gflux_projection_invalidate_locked(struct gflux_alias_mm *alias_mm,
				       unsigned long start, unsigned long end);

#endif
