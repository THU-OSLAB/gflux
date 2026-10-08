/*
 * core.c - core networking infrastructure
 */

#define pr_fmt(fmt) "<fnet> " KBUILD_MODNAME ": " fmt

#include <linux/etherdevice.h>
#include <linux/ip.h>
#include <linux/if_vlan.h>
#include <net/arp.h>
#include <net/ip.h>

#include "fnet.h"
#include "trans.h"
#include "core.h"
#include "mlx5.h"
#include "csum.h"
#include "ip.h"

#define IP_ID_SEED 0x42345323

static inline bool ip_hdr_supported(const struct iphdr *iphdr)
{
	/* must be IPv4, no IP options, no IP fragments */
	return (iphdr->version == IPVERSION &&
		iphdr->ihl == sizeof(*iphdr) / sizeof(uint32_t) &&
		(ntohs(iphdr->frag_off) & (IP_MF | IP_OFFSET)) == 0);
}

static __always_inline const struct iphdr *net_rx_parse_ipv4(struct mbuf *m)
{
	const struct iphdr *iphdr;
	uint16_t len;

	mbuf_mark_network_offset(m);
	iphdr = mbuf_pull_hdr_or_null(m, *iphdr);
	if (unlikely(!iphdr))
		return NULL;

	/* Did HW checksum verification pass? */
	if (m->csum_type != GFLUX_CHKSUM_TYPE_UNNECESSARY &&
	    chksum_internet(iphdr, sizeof(*iphdr)))
		return NULL;
	if (unlikely(!ip_hdr_supported(iphdr)))
		return NULL;
	len = be16_to_cpu(iphdr->tot_len) - sizeof(*iphdr);
	if (unlikely(mbuf_length(m) < len))
		return NULL;
	if (len < mbuf_length(m))
		mbuf_trim(m, mbuf_length(m) - len);

	return iphdr;
}

bool net_rx_fast_tcp(struct mbuf *m)
{
	const struct ethhdr *llhdr;
	const struct iphdr *iphdr;

	llhdr = mbuf_pull_hdr_or_null(m, *llhdr);
	if (unlikely(!llhdr || llhdr->h_proto != htons(ETH_P_IP)))
		return false;
	iphdr = net_rx_parse_ipv4(m);
	if (unlikely(!iphdr || iphdr->protocol != IPPROTO_TCP))
		return false;

	return net_rx_trans_match(m);
}

/*
 * TX Networking Functions
 */

static bool net_tx_one(struct fnet_cpu *cpu, struct mbuf *m)
{
	fnet_dbg("tx: mbuf 0x%llx len %u\n", (u64)m, mbuf_length(m));

	if (!fnet_mlx5_tx(cpu, m))
		return false;
	cpu->fast_tx++;
	return true;
}

/* drains overflow queues */
bool net_tx_drain_ofq(struct fnet_cpu *cpu)
{
	struct mbuf *m;

	while (!mbufq_empty(&cpu->txofq_mbuf)) {
		m = mbufq_peak_head(&cpu->txofq_mbuf);
		if (unlikely(!net_tx_one(cpu, m)))
			return false;
		mbufq_pop_head(&cpu->txofq_mbuf);
	}

	return true;
}

static void net_tx_raw_iok(struct mbuf *m)
{
	struct fnet_cpu *cpu;

	cpu = fnet_get_cpu();

	/* drain pending overflow packets first */
	if (unlikely(!mbufq_empty(&cpu->txofq_mbuf))) {
		if (!net_tx_drain_ofq(cpu)) {
			mbufq_push_tail(&cpu->txofq_mbuf, m);
			goto out;
		}
	}

	if (unlikely(!net_tx_one(cpu, m)))
		mbufq_push_tail(&cpu->txofq_mbuf, m);

out:
	fnet_put_cpu();
}

static void net_tx_raw(struct mbuf *m)
{
	net_tx_raw_iok(m);
}

/**
 * net_tx_eth - transmits an ethernet packet
 * @m: the mbuf to transmit
 * @type: the ethernet type (in native byte order)
 * @dhost: the destination MAC address
 *
 * The payload must start with the network (L3) header. The ethernet (L2)
 * header will be prepended by this function.
 *
 * @m must have been allocated with net_tx_alloc_mbuf().
 */
void net_tx_eth(struct mbuf *m, uint16_t type, const struct ethaddr *dhost)
{
	struct ethhdr *hdr;
	hdr = mbuf_push_hdr(m, *hdr);
	ether_addr_copy(hdr->h_source, fnet_dev->fast_net_mac);
	ether_addr_copy(hdr->h_dest, dhost->addr);
	hdr->h_proto = htons(type);
	net_tx_raw(m);
}

static void net_push_iphdr(struct mbuf *m, uint8_t proto, uint32_t daddr)
{
	struct iphdr *iphdr;

	/* populate IP header */
	iphdr = mbuf_push_hdr(m, *iphdr);
	iphdr->version = IPVERSION;
	iphdr->ihl = 5;
	iphdr->tos = IPTOS_DSCP_CS0 | IPTOS_ECN_NOTECT;
	iphdr->tot_len = htons(mbuf_length(m));
	iphdr->id = 0; /* see RFC 6864 */
	iphdr->frag_off = htons(IP_DF);
	iphdr->ttl = 64;
	iphdr->protocol = proto;
	iphdr->check = 0;
	iphdr->saddr = htonl(fnet_dev->fast_net_ip);
	iphdr->daddr = htonl(daddr);

	iphdr->check = ipv4_cksum(iphdr);
}

/* simple IP routing */
static uint32_t net_get_ip_route(uint32_t daddr)
{
	if ((daddr & fnet_dev->fast_net_netmask) !=
	    (fnet_dev->fast_net_ip & fnet_dev->fast_net_netmask))
		daddr = fnet_dev->fast_net_gateway;
	return daddr;
}

static bool net_lookup_valid_neigh(__be32 daddr, struct ethaddr *dhost)
{
	struct neighbour *neigh;
	bool found = false;

	rcu_read_lock();
	neigh = __ipv4_neigh_lookup_noref(fnet_dev->dev, (__force u32)daddr);
	if (likely(neigh && (READ_ONCE(neigh->nud_state) & NUD_VALID))) {
		ether_addr_copy(dhost->addr, neigh->ha);
		found = true;
	}
	rcu_read_unlock();

	return found;
}

static int net_probe_neigh(uint32_t daddr, struct ethaddr *dhost)
{
	struct neighbour *neigh;
	const u64 retry_delay = 100; /* in micros */
	__be32 daddr_be;
	int retry_cnt;

	daddr_be = htonl(daddr);
	if (likely(net_lookup_valid_neigh(daddr_be, dhost)))
		return 0;

	for (retry_cnt = 0; retry_cnt < 5; retry_cnt++) {
		neigh = neigh_lookup(&arp_tbl, &daddr_be, fnet_dev->dev);
		if (!neigh)
			neigh = neigh_create(&arp_tbl, &daddr_be,
					     fnet_dev->dev);
		if (IS_ERR(neigh))
			return PTR_ERR(neigh);

		if (READ_ONCE(neigh->nud_state) & NUD_VALID) {
			ether_addr_copy(dhost->addr, neigh->ha);
			neigh_release(neigh);
			return 0;
		}

		neigh_event_send(neigh, NULL);
		neigh_release(neigh);
		if (retry_cnt + 1 < 5)
			udelay(retry_delay);
	}

	return -EHOSTUNREACH;
}

/**
 * net_tx_ip - transmits an IP packet
 * @m: the mbuf to transmit
 * @proto: the transport protocol
 * @daddr: the destination IP address (in native byte order)
 *
 * The payload must start with the transport (L4) header. The IPv4 (L3) and
 * ethernet (L2) headers will be prepended by this function.
 *
 * @m must have been allocated with net_tx_alloc_mbuf().
 *
 * Returns 0 if successful. If successful, the mbuf will be freed when the
 * transmit completes. Otherwise, the mbuf still belongs to the caller.
 */
int net_tx_ip(struct mbuf *m, uint8_t proto, uint32_t daddr)
{
	struct ethaddr dhost;
	int ret;

	/* prepend the IP header */
	net_push_iphdr(m, proto, daddr);
	mbuf_mark_network_offset(m);

	/* ask NIC to calculate IP checksum */
	m->txflags |= GFLUX_OLFLAG_IP_CHKSUM | GFLUX_OLFLAG_IPV4;

	/* apply IP routing */
	daddr = net_get_ip_route(daddr);

	/* need to use ARP to resolve dhost */
	ret = net_probe_neigh(daddr, &dhost);
	if (unlikely(ret)) {
		/* An unrecoverable error occurred */
		mbuf_pull_hdr(m, struct iphdr);
		return ret;
	}

	net_tx_eth(m, ETH_P_IP, &dhost);
	return 0;
}
