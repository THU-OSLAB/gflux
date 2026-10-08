#ifndef _GFLUX_FNET_LOCAL_CACHE_H
#define _GFLUX_FNET_LOCAL_CACHE_H

#include <linux/percpu.h>
#include <linux/bottom_half.h>

#include "mbuf.h"
#include "context.h"

struct fnet_local_cache {
	struct mbuf *head;
	unsigned int count;
};

#ifdef CONFIG_GFLUX_FAST_NET_LOCAL_CACHE
static inline struct mbuf *
fnet_local_cache_pop(struct fnet_local_cache __percpu *caches)
{
	struct fnet_local_cache *cache;
	struct mbuf *m;

	fnet_cpu_enter();
	cache = this_cpu_ptr(caches);
	m = cache->head;
	if (likely(m)) {
		cache->head = m->next;
		cache->count--;
	}
	fnet_cpu_leave();

	return m;
}

static inline bool
fnet_local_cache_push(struct fnet_local_cache __percpu *caches,
		      struct mbuf *m, unsigned int max_count)
{
	struct fnet_local_cache *cache;
	bool cached = false;

	fnet_cpu_enter();
	cache = this_cpu_ptr(caches);
	if (likely(cache->count < max_count)) {
		m->next = cache->head;
		cache->head = m;
		cache->count++;
		cached = true;
	}
	fnet_cpu_leave();

	return cached;
}
#else
static inline struct mbuf *
fnet_local_cache_pop(struct fnet_local_cache __percpu *caches)
{
	(void)caches;
	return NULL;
}

static inline bool
fnet_local_cache_push(struct fnet_local_cache __percpu *caches,
		      struct mbuf *m, unsigned int max_count)
{
	(void)caches;
	(void)m;
	(void)max_count;
	return false;
}
#endif

#endif /* _GFLUX_FNET_LOCAL_CACHE_H */
