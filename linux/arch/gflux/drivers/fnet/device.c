// SPDX-License-Identifier: GPL-2.0
/* Guest mlx5 directpath attachment and polling ownership. */
#define pr_fmt(fmt) "gflux-fnet: " fmt

#include <linux/capability.h>
#include <linux/etherdevice.h>
#include <linux/inetdevice.h>
#include <linux/if_arp.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/nsproxy.h>
#include <linux/proc_fs.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <asm/idle.h>
#include <asm/platform.h>
#include <uapi/linux/sched/types.h>

#include <uapi/gflux/fnet.h>

#include "fnet.h"
#include "context.h"
#include "net.h"
#include "mlx5.h"

DEFINE_PER_CPU_ALIGNED(struct fnet_cpu, fnet_cpus);
struct fnet_netdev *fnet_dev;
static bool quarantined;

bool fnet_socket_enabled(void)
{
	struct fnet_netdev *fnet = smp_load_acquire(&fnet_dev);

	return fnet && net_eq(current->nsproxy->net_ns, dev_net(fnet->dev));
}

int fnet_poll_cpu(struct fnet_cpu *cpu, int budget)
{
	int received;

	if (!READ_ONCE(cpu->init) || cpu->polling)
		return 0;
	cpu->polling = true;
	cpu->polls++;
	received = fnet_mlx5_poll(cpu, budget);
	cpu->polling = false;
	return received;
}

void gflux_fast_net_poll(void)
{
	if (!fnet_socket_enabled())
		return;
	/* Bound epoll work, and share exactly the same per-CPU poll ownership
	 * with the background receiver. No cross-CPU CQ drain or migration.
	 */
	fnet_cpu_enter();
	fnet_poll_cpu(this_cpu_ptr(&fnet_cpus), 32);
	fnet_cpu_leave();
}

static int fnet_rx_thread(void *data)
{
	struct fnet_cpu *cpu = data;

	if (IS_ENABLED(CONFIG_GFLUX_FNET_RX_SCHED_IDLE)) {
		struct sched_param param = { .sched_priority = 0 };

		sched_setscheduler(current, SCHED_IDLE, &param);
	}

	while (!kthread_should_stop()) {
		unsigned long flags;
		bool sleep = false;
		int received;

		fnet_cpu_enter();
#ifdef CONFIG_GFLUX_FNET_WAKE_PROFILE
		{
			u64 wake = xchg(&cpu->wake_tsc, 0);

			if (wake) {
				u32 low, high;
				u64 ticks, us;
				unsigned int bin;

				asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) :: "memory");
				ticks = (((u64)high << 32) | low) - wake;
				us = div64_u64(ticks * 1000000, gflux_tsc_hz);
				bin = min_t(unsigned int, fls64(us), 15);
				cpu->wake_hist[bin]++;
				cpu->wake_samples++;
				cpu->wake_ticks += ticks;
				cpu->wake_max = max(cpu->wake_max, ticks);
			}
		}
#endif
		received = fnet_poll_cpu(cpu, 32);
		if (IS_ENABLED(CONFIG_GFLUX_FNET_IDLE_IRQ) &&
		    !received && !gflux_r3cpu_has_other_work()) {
			local_irq_save(flags);
			set_current_state(TASK_INTERRUPTIBLE);
			sleep = !fnet_direct_arm_rx(cpu);
			if (!sleep)
				__set_current_state(TASK_RUNNING);
			local_irq_restore(flags);
		}
		fnet_cpu_leave();
		if (sleep)
			schedule();
		else
			cond_resched();
		__set_current_state(TASK_RUNNING);
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

static long attach(unsigned long arg)
{
	struct gflux_fnet_config config;
	struct fnet_netdev *fnet;
	struct net_device *dev;
	struct in_device *indev;
	struct in_ifaddr *ifa;
	bool found = false;
	__be32 address;
	int cpu, ret;

	if (!capable(CAP_NET_ADMIN))
		return -EPERM;
	if (copy_from_user(&config, (void __user *)arg, sizeof(config)))
		return -EFAULT;
	if (config.version != GFLUX_FNET_CONFIG_VERSION ||
	    config.reserved || !config.ifindex ||
	    !config.address || !config.netmask)
		return -EINVAL;
	rtnl_lock();
	if (READ_ONCE(fnet_dev) || quarantined) {
		ret = -EBUSY;
		goto out;
	}
	dev = dev_get_by_index(current->nsproxy->net_ns, config.ifindex);
	if (!dev) {
		ret = -ENODEV;
		goto out;
	}
	if (dev->type != ARPHRD_ETHER || !(dev->flags & IFF_UP) ||
	    dev->mtu > GFLUX_FNET_MTU || dev->mtu < 68) {
		ret = -EINVAL;
		goto put;
	}
	indev = __in_dev_get_rtnl(dev);
	if (indev) {
		in_dev_for_each_ifa_rtnl(ifa, indev) {
			if (ifa->ifa_local == htonl(config.address) &&
			    ifa->ifa_mask == htonl(config.netmask))
				found = true;
		}
	}
	if (!found) {
		ret = -EADDRNOTAVAIL;
		goto put;
	}
	fnet = kzalloc(sizeof(*fnet), GFP_KERNEL);
	if (!fnet) {
		ret = -ENOMEM;
		goto put;
	}
	fnet->dev = dev;
	fnet->fast_net_ip = config.address;
	fnet->fast_net_netmask = config.netmask;
	fnet->fast_net_gateway = config.gateway;
	ether_addr_copy(fnet->fast_net_mac, dev->dev_addr);
	for_each_possible_cpu(cpu) {
		struct fnet_cpu *local = &per_cpu(fnet_cpus, cpu);

		local->fnet = fnet;
		mbufq_init(&local->txofq_mbuf);
		fnet->cpus[cpu] = local;
	}
	ret = fnet_direct_prepare(fnet);
	if (ret)
		goto release;
	gflux_trans_init(config.address);
	ret = gflux_tcp_init();
	if (ret)
		goto release;
	/* Bind all workers before packets can arrive. The RX thread observes
	 * init only after the control plane has activated its queues.
	 */
	for_each_possible_cpu(cpu) {
		struct fnet_cpu *local = fnet->cpus[cpu];

		local->thread = kthread_create_on_cpu(fnet_rx_thread, local, cpu, "fnet-rx/%u");
		if (IS_ERR(local->thread)) {
			ret = PTR_ERR(local->thread);
			local->thread = NULL;
			goto threads;
		}
	}
	ret = fnet_direct_activate(fnet);
	if (ret)
		goto threads;
	smp_store_release(&fnet_dev, fnet);
	for_each_possible_cpu(cpu) {
		smp_store_release(&fnet->cpus[cpu]->init, true);
		if (fnet->cpus[cpu]->thread)
			wake_up_process(fnet->cpus[cpu]->thread);
	}
	address = htonl(config.address);
	pr_info("mlx5-direct interface=%s address=%pI4\n", dev->name, &address);
	goto out;
threads:
	for_each_possible_cpu(cpu) {
		if (fnet->cpus[cpu]->thread)
			kthread_stop(fnet->cpus[cpu]->thread);
	}
release:
	gflux_tcp_stop();
	if (fnet_direct_release(fnet)) {
		quarantined = true;
		pr_err("attachment cleanup quarantined; device reference and buffers retained\n");
		goto out;
	}
	for_each_possible_cpu(cpu) {
		fnet->cpus[cpu]->fnet = NULL;
		fnet->cpus[cpu]->thread = NULL;
	}
	kfree(fnet);
put:
	dev_put(dev);
out:
	rtnl_unlock();
	return ret;
}

static long control_ioctl(struct file *file, unsigned int command, unsigned long arg)
{
	return command == GFLUX_FNET_ATTACH ? attach(arg) : -ENOTTY;
}

static const struct file_operations control_fops = {
	.owner = THIS_MODULE,
	.open = nonseekable_open,
	.unlocked_ioctl = control_ioctl,
	.compat_ioctl = control_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice control = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "fnet-control",
	.fops = &control_fops,
};

static int stats_show(struct seq_file *seq, void *unused)
{
	struct fnet_netdev *fnet = smp_load_acquire(&fnet_dev);
	unsigned long rx = 0, tx = 0, polls = 0, arms = 0, wakes = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		struct fnet_cpu *local = &per_cpu(fnet_cpus, cpu);

		rx += READ_ONCE(local->fast_rx);
		tx += READ_ONCE(local->fast_tx);
		polls += READ_ONCE(local->polls);
		arms += READ_ONCE(local->rx_arms);
		wakes += READ_ONCE(local->rx_wakes);
	}
	seq_printf(seq, "backend %s\ninterface %s\nfast_rx_packets %lu\nfast_tx_packets %lu\npoll_calls %lu\nrx_irq_arms %lu\nrx_irq_wakes %lu\n",
		   fnet ? "mlx5-direct" : "none", fnet ? fnet->dev->name : "none", rx, tx, polls, arms, wakes);
#ifdef CONFIG_GFLUX_FNET_WAKE_PROFILE
	for_each_possible_cpu(cpu) {
		struct fnet_cpu *local = &per_cpu(fnet_cpus, cpu);
		unsigned int bin;

		seq_printf(seq, "wake_latency_r3cpu %d samples %llu ticks %llu max_ticks %llu tsc_hz %llu\n",
			cpu, READ_ONCE(local->wake_samples), READ_ONCE(local->wake_ticks),
			READ_ONCE(local->wake_max), gflux_tsc_hz);
		for (bin = 0; bin < 16; bin++)
			seq_printf(seq, "wake_hist %d %u %llu\n", cpu, bin, READ_ONCE(local->wake_hist[bin]));
	}
#endif
	return 0;
}

static int __init device_init(void)
{
	int ret = misc_register(&control);

	if (ret)
		return ret;
	if (IS_ENABLED(CONFIG_PROC_FS) &&
	    !proc_create_single("gflux_fnet", 0444, NULL, stats_show)) {
		misc_deregister(&control);
		return -ENOMEM;
	}
	return 0;
}
device_initcall(device_init);
