// SPDX-License-Identifier: GPL-2.0
/*
 * Exec agent channel. The runtime hands the host process a listening
 * SOCK_SEQPACKET socket and names its host descriptor with gflux.agent=<fd>.
 * The guest agent opens /dev/gflux-agent once and accepts one host connection
 * per exec; read and write on a connection move one whole record.
 *
 * The host-event interrupt wakes the waiters for the affected socket.
 * All host reads, writes and accepts are nonblocking.
 */
#define pr_fmt(fmt) "agent: " fmt

#include <asm/event.h>
#include <asm/host_call.h>
#include <linux/anon_inodes.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/miscdevice.h>
#include <linux/net.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <gflux/linux/agent.h>

#define AGENT_READABLE (EPOLLIN | EPOLLRDNORM)
#define AGENT_WRITABLE (EPOLLOUT | EPOLLWRNORM)

static long agent_listener = -1;
static atomic_t agent_opened = ATOMIC_INIT(0);
static struct gflux_host_watch listener_watch;

static int __init agent_setup(char *value)
{
	return !kstrtol(value, 10, &agent_listener);
}
__setup("gflux.agent=", agent_setup);

/* Leave the direction ready until a nonblocking call drains it to EAGAIN.
 * Another guest task may have installed a waiter during the host call.
 */
static void agent_ready(struct gflux_host_watch *watch, unsigned int events)
{
	atomic_or(events, &watch->ready);
	wake_up_interruptible_poll(&watch->wait, events);
}

static int agent_wait(struct file *file, unsigned int events)
{
	struct gflux_host_watch *watch = file->private_data;
	int ret = gflux_host_watch_arm(watch, events & (EPOLLIN | EPOLLOUT));

	if (ret < 0)
		return ret;
	if (ret)
		agent_ready(watch, events);
	if (file->f_flags & O_NONBLOCK)
		return -EAGAIN;
	return wait_event_interruptible(watch->wait,
		atomic_read(&watch->ready) & (events | EPOLLERR | EPOLLHUP));
}

static ssize_t agent_read(struct file *file, char __user *buf, size_t len,
			  loff_t *pos)
{
	struct gflux_host_watch *watch = file->private_data;
	void *record;
	long ret;

	len = min_t(size_t, len, GFLUX_AGENT_MESSAGE_MAX);
	record = kmalloc(len, GFP_KERNEL);
	if (!record)
		return -ENOMEM;
	for (;;) {
		atomic_andnot(AGENT_READABLE, &watch->ready);
		ret = host_read(watch->fd, record, len);
		if (ret != -EAGAIN) {
			agent_ready(watch, AGENT_READABLE);
			break;
		}
		ret = agent_wait(file, AGENT_READABLE);
		if (ret)
			break;
	}
	if (ret > 0 && copy_to_user(buf, record, ret))
		ret = -EFAULT;
	kfree(record);
	return ret;
}

static ssize_t agent_write(struct file *file, const char __user *buf,
			   size_t len, loff_t *pos)
{
	struct gflux_host_watch *watch = file->private_data;
	void *record;
	long ret;

	if (len > GFLUX_AGENT_MESSAGE_MAX)
		return -EMSGSIZE;
	record = memdup_user(buf, len);
	if (IS_ERR(record))
		return PTR_ERR(record);
	/* MSG_NOSIGNAL: a closed peer must not raise SIGPIPE on the host process. */
	for (;;) {
		atomic_andnot(AGENT_WRITABLE, &watch->ready);
		ret = host_send(watch->fd, record, len, MSG_NOSIGNAL);
		if (ret != -EAGAIN) {
			agent_ready(watch, AGENT_WRITABLE);
			break;
		}
		ret = agent_wait(file, AGENT_WRITABLE);
		if (ret)
			break;
	}
	kfree(record);
	return ret;
}

static __poll_t agent_poll(struct file *file, poll_table *wait)
{
	struct gflux_host_watch *watch = file->private_data;

	poll_wait(file, &watch->wait, wait);
	return atomic_read(&watch->ready);
}

static int agent_release(struct inode *inode, struct file *file)
{
	struct gflux_host_watch *watch = file->private_data;

	gflux_host_watch_unregister(watch);
	host_close(watch->fd);
	kfree(watch);
	return 0;
}

static const struct file_operations agent_connection_fops = {
	.read = agent_read,
	.write = agent_write,
	.poll = agent_poll,
	.release = agent_release,
};

static long agent_accept(struct file *file)
{
	struct gflux_host_watch *watch;
	long fd;
	int ret;

	for (;;) {
		atomic_andnot(AGENT_READABLE, &listener_watch.ready);
		fd = host_accept4(agent_listener, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (fd != -EAGAIN) {
			agent_ready(&listener_watch, AGENT_READABLE);
			if (fd < 0)
				return fd;
			break;
		}
		ret = agent_wait(file, AGENT_READABLE);
		if (ret)
			return ret;
	}
	watch = kmalloc(sizeof(*watch), GFP_KERNEL);
	if (!watch) {
		ret = -ENOMEM;
		goto close;
	}
	ret = gflux_host_watch_register(watch, fd, POLLIN | POLLOUT);
	if (ret < 0)
		goto free;
	ret = anon_inode_getfd("[gflux-agent]", &agent_connection_fops, watch,
			       O_RDWR | O_CLOEXEC | (file->f_flags & O_NONBLOCK));
	if (ret >= 0)
		return ret;
	gflux_host_watch_unregister(watch);
free:
	kfree(watch);
close:
	host_close(fd);
	return ret;
}

static long agent_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return cmd == GFLUX_AGENT_ACCEPT ? agent_accept(file) : -ENOTTY;
}

/* One agent owns the listener; a later opener cannot take its connections. */
static int agent_open(struct inode *inode, struct file *file)
{
	int ret;

	if (agent_listener < 0)
		return -ENODEV;
	if (atomic_xchg(&agent_opened, 1))
		return -EBUSY;
	file->private_data = &listener_watch;
	ret = host_fcntl(agent_listener, F_SETFL, O_NONBLOCK);
	if (!ret)
		ret = gflux_host_watch_register(&listener_watch, agent_listener, POLLIN);
	if (ret < 0)
		atomic_set(&agent_opened, 0);
	return ret;
}

/* The listener closes with its agent, so the runtime sees refused connections. */
static int agent_listener_release(struct inode *inode, struct file *file)
{
	gflux_host_watch_unregister(&listener_watch);
	host_close(agent_listener);
	agent_listener = -1;
	return 0;
}

static const struct file_operations agent_listener_fops = {
	.owner = THIS_MODULE,
	.open = agent_open,
	.unlocked_ioctl = agent_ioctl,
	.poll = agent_poll,
	.release = agent_listener_release,
};

static struct miscdevice agent_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = GFLUX_AGENT_DEVICE,
	.fops = &agent_listener_fops,
	.mode = 0600,
};

static int __init agent_init(void)
{
	return misc_register(&agent_device);
}
device_initcall(agent_init);
