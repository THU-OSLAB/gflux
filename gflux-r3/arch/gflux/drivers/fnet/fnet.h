#ifndef _GFLUX_FNET_DEVICE_H
#define _GFLUX_FNET_DEVICE_H

#include <linux/netdevice.h>
#include <uapi/asm/fnet.h>

#include "mbuf.h"

struct fnet_cpu;
struct fnet_netdev;

struct fnet_mlx5;
struct fnet_direct;
struct fnet_mlx5_rxq;
struct fnet_mlx5_txq;

struct fnet_cpu {
	bool init;
	struct fnet_netdev *fnet;
	struct task_struct *thread;
	struct {
		struct fnet_mlx5_rxq *rxq;
		struct fnet_mlx5_txq *txq;
	} mlx5;
	/* Only this CPU updates these counters while polling/preemption is held. */
	unsigned long fast_rx, fast_tx, polls;
	unsigned long rx_arms, rx_wakes;
#ifdef CONFIG_GFLUX_FNET_WAKE_PROFILE
	u64 wake_tsc;
	u64 wake_hist[16];
	u64 wake_samples, wake_ticks, wake_max;
#endif
	bool polling;
	/* pending overflow packets */
	struct mbufq txofq_mbuf;
} ____cacheline_aligned;

DECLARE_PER_CPU_ALIGNED(struct fnet_cpu, fnet_cpus);

static inline struct fnet_cpu *fnet_get_cpu(void)
{
	preempt_disable();
	return this_cpu_ptr(&fnet_cpus);
}

static inline void fnet_put_cpu(void)
{
	preempt_enable();
}

struct fnet_netdev {
	struct fnet_direct *direct;
	struct net_device *dev;
	struct fnet_cpu *cpus[NR_CPUS];
	struct fnet_mlx5 *mlx5;
#ifdef CONFIG_GFLUX_FAST_NET
	uint8_t fast_net_mac[ETH_ALEN];
	uint32_t fast_net_ip;
	uint32_t fast_net_netmask;
	uint32_t fast_net_gateway;
#endif
};

extern struct fnet_netdev *fnet_dev;
int fnet_direct_prepare(struct fnet_netdev *fnet);
int fnet_direct_activate(struct fnet_netdev *fnet);
int fnet_direct_release(struct fnet_netdev *fnet);
bool fnet_direct_arm_rx(struct fnet_cpu *cpu);
struct mbuf *fnet_direct_alloc_tx(struct fnet_netdev *fnet);
void fnet_direct_free_tx(struct fnet_netdev *fnet, struct mbuf *m);
int fnet_poll_cpu(struct fnet_cpu *cpu, int budget);

#ifdef CONFIG_DEBUG_FNET
#define fnet_dbg(fmt, ...) pr_info(fmt, ##__VA_ARGS__)
#else
#define fnet_dbg(fmt, ...) \
	do {               \
	} while (0)
#endif

#endif
