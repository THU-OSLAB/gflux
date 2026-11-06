/*
 * txbuf.c - registered directpath TX mbufs with per-CPU caching
 */

#define pr_fmt(fmt) "<fnet> " KBUILD_MODNAME ": " fmt

#include <linux/etherdevice.h>

#include "fnet.h"
#include "core.h"
#include "local_cache.h"

#define TX_MBUF_CPU_CACHE_SIZE 128

static DEFINE_PER_CPU(struct fnet_local_cache, tx_mbuf_cpu_caches);

static struct mbuf *__net_tx_alloc_mbuf(void)
{
	struct mbuf *m;

	m = fnet_local_cache_pop(&tx_mbuf_cpu_caches);

	if (unlikely(!m)) {
		struct fnet_netdev *fnet = READ_ONCE(fnet_dev);

		if (!fnet)
			return NULL;
		m = fnet_direct_alloc_tx(fnet);
		if (m)
			m->release_data = (unsigned long)fnet;
	}
	return m;
}

static void __net_tx_free_mbuf(struct mbuf *m)
{
	if (unlikely(!fnet_local_cache_push(&tx_mbuf_cpu_caches, m,
					    TX_MBUF_CPU_CACHE_SIZE)))
		fnet_direct_free_tx((struct fnet_netdev *)m->release_data, m);
}

void net_tx_release_mbuf(struct mbuf *m)
{
	__net_tx_free_mbuf(m);
}

struct mbuf *net_tx_alloc_mbuf(size_t header_len)
{
	struct mbuf *m;
	unsigned char *buf;

	m = __net_tx_alloc_mbuf();
	if (unlikely(!m)) {
		pr_warn("out of mbufs\n");
		return NULL;
	}

	buf = (unsigned char *)m + MBUF_HEAD_LEN;
	mbuf_init(m, buf, GFLUX_FNET_MTU + eth_headroom(), header_len);
	m->txflags = 0;
	m->release = net_tx_release_mbuf;
	return m;
}
