// SPDX-License-Identifier: GPL-2.0
/*
 * net: a netdev whose frames travel through an AF_PACKET socket of the
 * host process.
 *
 * The guest kernel is code inside the host process, so the host's socket API
 * is this same kernel's: open, bind and send/recv are host system calls, and
 * the socket's readiness reaches the driver as a guest event vector. The
 * driver copies once between the skb and a flat buffer in each direction,
 * which is the one copy the design budgets for; a ring backend replaces the
 * buffer later without changing this interface.
 */
#include <linux/etherdevice.h>
#include <linux/if.h>
#include <linux/if_packet.h>
#include <linux/if_vlan.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/net.h>
#include <linux/netdevice.h>
#include <linux/poll.h>
#include <linux/skbuff.h>
#include <linux/socket.h>
#include <linux/sockios.h>
#include <linux/string.h>
#include <asm/event.h>
#include <asm/host_call.h>

/* One frame including Ethernet headers; larger frames are refused. */
#define GFLUX_NET_FRAME_MAX 2048
#define GFLUX_NET_NAME "gflux%d"

struct gflux_net {
	struct net_device *dev;
	struct napi_struct napi;
	struct net_device_stats stats;
	int host_fd;
	u8 *rx_buf;
};

/* Host interface the packet socket binds to, set from the guest command line. */
static char gflux_net_host_if[IFNAMSIZ] = "eth1";

static int __init gflux_net_host_if_setup(char *str)
{
	strscpy(gflux_net_host_if, str, IFNAMSIZ);
	return 1;
}
__setup("gflux_net.ifname=", gflux_net_host_if_setup);

static int gflux_net_rx_poll(struct napi_struct *napi, int budget)
{
	struct gflux_net *gn = container_of(napi, struct gflux_net, napi);
	struct net_device *dev = gn->dev;
	int work = 0;

	while (work < budget) {
		struct sk_buff *skb;
		long len;

		len = host_recvfrom(gn->host_fd, gn->rx_buf,
				    GFLUX_NET_FRAME_MAX, MSG_DONTWAIT, NULL, NULL);
		if (len < 0) {
			if (len != -EAGAIN && len != -EINTR)
				gn->stats.rx_errors++;
			break;
		}
		work++;
		if (len < ETH_HLEN || len > dev->mtu + ETH_HLEN + VLAN_HLEN) {
			gn->stats.rx_length_errors++;
			continue;
		}
		skb = netdev_alloc_skb_ip_align(dev, len);
		if (!skb) {
			gn->stats.rx_dropped++;
			continue;
		}
		skb_put_data(skb, gn->rx_buf, len);
		skb->protocol = eth_type_trans(skb, dev);
		gn->stats.rx_packets++;
		gn->stats.rx_bytes += len;
		napi_gro_receive(napi, skb);
	}
	if (work < budget)
		napi_complete_done(napi, work);
	return work;
}

/*
 * The socket is ready for reading or writing. Both are handled by resuming
 * work that was stopped earlier, so nothing is drained here: the poll runs in
 * interrupt context and must not sleep.
 */
static void gflux_net_event(void *data)
{
	struct gflux_net *gn = data;

	napi_schedule(&gn->napi);
	if (netif_queue_stopped(gn->dev))
		netif_wake_queue(gn->dev);
}

static netdev_tx_t gflux_net_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct gflux_net *gn = netdev_priv(dev);
	unsigned int len = skb->len;
	void *buf;
	long ret;

	if (unlikely(gn->host_fd < 0 || len > GFLUX_NET_FRAME_MAX)) {
		gn->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	buf = kmalloc(len, GFP_ATOMIC);
	if (unlikely(!buf)) {
		gn->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	skb_copy_bits(skb, 0, buf, len);
	ret = host_sendto(gn->host_fd, buf, len, MSG_DONTWAIT, NULL, 0);
	kfree(buf);
	if (ret == -ENOBUFS) {
		/* Allocation failure in the host; no wake follows, so drop. */
		gn->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (ret == -EAGAIN) {
		struct pollfd pfd = { .fd = gn->host_fd, .events = POLLOUT };

		netif_stop_queue(dev);
		/*
		 * The readiness event is edge triggered: a wake that arrived
		 * before the queue stopped would be lost. Ask once.
		 */
		if (host_poll(&pfd, 1, 0) > 0)
			netif_wake_queue(dev);
		return NETDEV_TX_BUSY;
	}
	if (ret != len) {
		gn->stats.tx_errors++;
	} else {
		gn->stats.tx_packets++;
		gn->stats.tx_bytes += len;
	}
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static void gflux_net_get_stats64(struct net_device *dev,
				  struct rtnl_link_stats64 *stats)
{
	struct gflux_net *gn = netdev_priv(dev);

	stats->rx_packets = gn->stats.rx_packets;
	stats->tx_packets = gn->stats.tx_packets;
	stats->rx_bytes = gn->stats.rx_bytes;
	stats->tx_bytes = gn->stats.tx_bytes;
	stats->rx_errors = gn->stats.rx_errors;
	stats->tx_errors = gn->stats.tx_errors;
	stats->rx_dropped = gn->stats.rx_dropped;
	stats->tx_dropped = gn->stats.tx_dropped;
	stats->rx_length_errors = gn->stats.rx_length_errors;
}

static int gflux_net_open(struct net_device *dev)
{
	struct gflux_net *gn = netdev_priv(dev);
	struct sockaddr_ll sll = {
		.sll_family = AF_PACKET,
		.sll_protocol = htons(ETH_P_ALL),
	};
	struct packet_mreq mreq = {};
	struct ifreq ifr = {};
	long fd, err;

	fd = host_socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (fd < 0)
		return fd;
	strscpy(ifr.ifr_name, gflux_net_host_if, IFNAMSIZ);
	err = host_ioctl(fd, SIOCGIFINDEX, (unsigned long)&ifr);
	if (err < 0)
		goto close;
	sll.sll_ifindex = ifr.ifr_ifindex;
	err = host_bind(fd, (struct sockaddr *)&sll, sizeof(sll));
	if (err < 0)
		goto close;
	/* Frames of this interface reach the socket even if not addressed to us. */
	mreq.mr_ifindex = sll.sll_ifindex;
	mreq.mr_type = PACKET_MR_PROMISC;
	err = host_setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mreq,
			      sizeof(mreq));
	if (err < 0)
		goto close;

	/* The guest stack builds frames from dev_addr: take the host's. */
	err = host_ioctl(fd, SIOCGIFHWADDR, (unsigned long)&ifr);
	if (err < 0)
		goto close;
	eth_hw_addr_set(dev, ifr.ifr_hwaddr.sa_data);

	gn->rx_buf = kmalloc(GFLUX_NET_FRAME_MAX, GFP_KERNEL);
	if (!gn->rx_buf) {
		err = -ENOMEM;
		goto close;
	}
	err = gflux_host_event_register(fd, POLLIN | POLLOUT | POLLERR | POLLHUP,
					gflux_net_event, gn);
	if (err < 0)
		goto free_buf;
	gn->host_fd = fd;
	napi_enable(&gn->napi);
	netif_start_queue(dev);
	netif_carrier_on(dev);
	return 0;

free_buf:
	kfree(gn->rx_buf);
	gn->rx_buf = NULL;
close:
	host_close(fd);
	return err;
}

static int gflux_net_stop(struct net_device *dev)
{
	struct gflux_net *gn = netdev_priv(dev);

	netif_carrier_off(dev);
	if (gn->host_fd >= 0)
		gflux_host_event_unbind(gn->host_fd);
	netif_stop_queue(dev);
	napi_disable(&gn->napi);
	if (gn->host_fd >= 0) {
		int fd = gn->host_fd;

		gn->host_fd = -1;
		host_close(fd);
	}
	kfree(gn->rx_buf);
	gn->rx_buf = NULL;
	return 0;
}

static const struct net_device_ops gflux_net_ops = {
	.ndo_open = gflux_net_open,
	.ndo_stop = gflux_net_stop,
	.ndo_start_xmit = gflux_net_xmit,
	.ndo_get_stats64 = gflux_net_get_stats64,
};

static void gflux_net_setup(struct net_device *dev)
{
	struct gflux_net *gn = netdev_priv(dev);

	ether_setup(dev);
	dev->netdev_ops = &gflux_net_ops;
	/* No offloads: the host socket has no checksum or segmentation help. */
	dev->features = 0;
	dev->hw_features = 0;
	dev->vlan_features = 0;
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = ETH_DATA_LEN;
	gn->dev = dev;
	gn->host_fd = -1;
}

static int __init gflux_net_init(void)
{
	struct net_device *dev;
	struct gflux_net *gn;
	int err;

	dev = alloc_netdev(sizeof(*gn), GFLUX_NET_NAME, NET_NAME_UNKNOWN,
			   gflux_net_setup);
	if (!dev)
		return -ENOMEM;
	gn = netdev_priv(dev);
	netif_napi_add(dev, &gn->napi, gflux_net_rx_poll);
	err = register_netdev(dev);
	if (err) {
		free_netdev(dev);
		return err;
	}
	pr_info("gflux_net: %s over host interface %s\n", dev->name,
		gflux_net_host_if);
	return 0;
}
device_initcall(gflux_net_init);
