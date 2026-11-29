#ifndef _GFLUX_KMOD_MM_H
#define _GFLUX_KMOD_MM_H

#include <linux/atomic.h>
#include <linux/hash.h>
#include <linux/kref.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/xarray.h>

#include "switcher.h"

struct file;
struct mm_struct;
struct vm_area_struct;
struct gflux_fork_mm_entry;

#define TIF_HOOK_ACTIVE 30

#define GFLUX_ALIAS_LOCK_BITS 6
#define GFLUX_ALIAS_LOCK_COUNT (1U << GFLUX_ALIAS_LOCK_BITS)

#define GFLUX_FORK_MM_CACHE_SIZE 8
#define GFLUX_FORK_MM_RETRY_SIZE 4
#define gflux_proc_xa_limit XA_LIMIT(1, UINT_MAX)

struct gflux_fork_mm_retry {
	struct mm_struct *parent;
	unsigned int remaining;
};

struct gflux_proc {
	int key;
	refcount_t refs;
	bool released;
	/* Immutable construction intent, not a readiness or gate state. */
	bool for_fork;
	/* Structural reference identifies the parent without retaining its VMAs. */
	struct mm_struct *fork_parent;
	struct rcu_head rcu;

	atomic_t alias_state;
	/* Parent host mm whose private aliases this fork gate protects. */
	struct mm_struct *alias_gate_mm;

	/* Host mm_struct bound to this gflux process slot. */
	struct mm_struct *mm;
	/* Application-only root, never created by copying trusted mappings. */
	struct mm_struct *app_mm;
	struct gflux_app_view *app_view;
	struct mutex app_lock;

	/* Fault and swap accounting for the bound host mm. */
	unsigned long min_flt;
	unsigned long maj_flt;
	/* Context-switch counters. */
	unsigned long nvcsw;
	unsigned long nivcsw;
};

/* Only the bound Linux task writes active. Its context retains both
 * references through the last in-flight ioctl.
 */
struct gflux_host_thread_mm {
	struct pid *owner;
	struct gflux_proc *active;
	struct gflux_thread *thread;
};

struct gflux_mm_ctx {
	struct mutex lock;
	struct xarray procs;
	struct xarray host_threads;
	/* Guest CPU number to its host thread, for posting guest vectors. */
	struct xarray guest_cpus;
	int next_proc_key;
	struct gflux_proc proc0;
	struct kref refcount;
	pid_t owner_tgid;
	struct list_head base_maps;
	bool base_maps_ready;
	/* Runtime mappings captured before application image construction. */
	struct mm_struct *exec_mm;
	/* Long-term pins that keep raw PFN aliases migration-safe. */
	struct list_head alias_mms[GFLUX_ALIAS_LOCK_COUNT];
	/* Weak index of independently held source pages, keyed by host PFN. */
	struct xarray alias_sources;
	struct list_head registry_node;
	spinlock_t fork_cache_lock;
	struct gflux_fork_mm_entry *fork_cache[GFLUX_FORK_MM_CACHE_SIZE];
	bool fork_cache_stopping;
	unsigned int fork_cache_next;
	struct gflux_fork_mm_retry fork_retry[GFLUX_FORK_MM_RETRY_SIZE];
	unsigned int fork_retry_next;
};

/* Host hook lifetime. */
extern int gflux_mm_hook_init(void);
extern void gflux_mm_hook_exit(void);
extern int gflux_mm_hook_install(void);
extern int gflux_mm_hook_remove(void);

/* Context and process-slot ownership. */
extern int gflux_mm_setup_ctx(struct file *filp);
extern void gflux_mm_ctx_release(struct kref *ref);
extern struct gflux_mm_ctx *gflux_mm_ctx_get_current(void);
extern struct gflux_mm_ctx *gflux_mm_ctx_get_current_rcu(void);
extern void gflux_mm_ctx_put(struct gflux_mm_ctx *ctx);
extern void gflux_proc_put(struct gflux_mm_ctx *ctx, int proc_key,
			  struct gflux_proc *proc);

/* Execution-MM lifecycle. */
extern int gflux_copy_mm(struct gflux_mm_ctx *ctx, int __user *proc_key_ptr,
			bool for_fork, bool paired);
extern int gflux_release_mm(struct gflux_mm_ctx *ctx, int proc_key);
extern int gflux_switch_mm(struct gflux_mm_ctx *ctx, int proc_key_to,
			  int proc_key_from);
/* Consumes the caller's referenced target on both success and failure. */
extern int gflux_switch_mm_proc(struct gflux_mm_ctx *ctx, int proc_key_from,
			       struct gflux_proc *proc_to);
extern int gflux_execve(unsigned long arg);
extern struct gflux_host_thread_mm *gflux_host_thread_mm(struct gflux_mm_ctx *ctx, int from);
extern int gflux_fork_alias_begin(struct gflux_mm_ctx *ctx, int proc_key);
extern int gflux_fork_alias_end(struct gflux_mm_ctx *ctx, int proc_key);

/* Alias serialization and mapping operations. */
extern struct mutex gflux_alias_locks[GFLUX_ALIAS_LOCK_COUNT];

static inline unsigned int gflux_alias_bucket(struct mm_struct *mm)
{
	return hash_ptr(mm, GFLUX_ALIAS_LOCK_BITS);
}

static inline struct mutex *gflux_alias_mm_lock(struct mm_struct *mm)
{
	return &gflux_alias_locks[gflux_alias_bucket(mm)];
}

extern int gflux_alias_pages(struct gflux_mm_ctx *ctx, unsigned long arg);
extern int gflux_prepare_alias_reservation(struct gflux_mm_ctx *ctx,
					  unsigned long arg);
extern int gflux_unalias_pages(struct gflux_mm_ctx *ctx, unsigned long arg);
extern int gflux_unalias_user_mm(struct gflux_mm_ctx *ctx, int proc_key);
extern int gflux_flush_user_mm(struct gflux_mm_ctx *ctx, int proc_key);
extern int gflux_unalias_kernel_pages(struct gflux_mm_ctx *ctx,
				     unsigned long arg);
extern int gflux_alias_munmap_range(struct gflux_mm_ctx *ctx, unsigned long start,
				   size_t len);
extern void gflux_alias_release_mm(struct gflux_mm_ctx *ctx,
				  struct mm_struct *mm);

/* Optional fault projections. */
extern int gflux_projection_hook_init(void);
extern void gflux_projection_hook_exit(void);
extern int gflux_bind_fork_projection(struct gflux_mm_ctx *ctx, unsigned long arg);

/* Mapping observations. */
extern int gflux_mm_get_base_maps(struct gflux_mm_ctx *ctx, unsigned long arg);
extern int gflux_mm_get_app_maps(struct gflux_mm_ctx *ctx, unsigned long arg);
extern int gflux_mm_get_app_smaps(struct gflux_mm_ctx *ctx, unsigned long arg);

/* Coherent control and elastic backing objects. */
extern int gflux_elastic_create(unsigned long arg);
extern bool gflux_control_vma_shared(const struct vm_area_struct *vma);
extern bool gflux_backing_vma_shared(const struct vm_area_struct *vma);

#endif /* _GFLUX_KMOD_MM_H */
