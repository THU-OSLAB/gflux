// SPDX-License-Identifier: GPL-2.0
/*
 * Exec agent channel. The runtime hands the host process a listening
 * SOCK_SEQPACKET socket and names its host descriptor with gflux.agent=<fd>.
 * The guest agent opens /dev/gflux-agent once and accepts one host connection
 * per exec; read and write on a connection move one whole record.
 *
 * Every host descriptor here is non-blocking and owned by the host process for
 * SIGIO. The host signal path calls gflux_agent_wake() for each SIGIO, and every
 * sleeper polls its own descriptor again, so a coalesced SIGIO loses no wakeup.
 */
#define pr_fmt(fmt) "agent: " fmt

#include "../syscall.h"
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
#include <asm/host_signal.h>
#include <asm/unistd.h>
#include <gflux/linux/agent.h>

static long agent_listener = -1;
static atomic_t agent_opened = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(agent_wait);

static int __init agent_setup(char *value)
{
	return !kstrtol(value, 10, &agent_listener);
}
__setup("gflux.agent=", agent_setup);

void gflux_agent_wake(void)
{
	wake_up_interruptible_all(&agent_wait);
}

static __poll_t agent_host_poll(long fd)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };

	if (host_syscall(__NR_poll, &pfd, 1, 0) < 0)
		return EPOLLERR;
	return demangle_poll(pfd.revents);
}

/* Sleep until the host descriptor is ready for mask, failed or hung up. */
static int agent_wait_host(long fd, __poll_t mask)
{
	return wait_event_interruptible(agent_wait,
		agent_host_poll(fd) & (mask | EPOLLERR | EPOLLHUP));
}

static int agent_host_async(long fd)
{
	long ret = host_syscall(__NR_fcntl, fd, F_SETOWN, host_syscall(__NR_getpid));

	if (ret < 0)
		return ret;
	return host_syscall(__NR_fcntl, fd, F_SETFL, O_NONBLOCK | FASYNC);
}

static ssize_t agent_read(struct file *file, char __user *buf, size_t len,
			  loff_t *pos)
{
	long fd = (long)file->private_data;
	void *record;
	long ret;

	len = min_t(size_t, len, GFLUX_AGENT_MESSAGE_MAX);
	record = kmalloc(len, GFP_KERNEL);
	if (!record)
		return -ENOMEM;
	while ((ret = host_syscall(__NR_read, fd, record, len)) == -EAGAIN &&
	       !(file->f_flags & O_NONBLOCK)) {
		ret = agent_wait_host(fd, EPOLLIN);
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
	long fd = (long)file->private_data;
	void *record;
	long ret;

	if (len > GFLUX_AGENT_MESSAGE_MAX)
		return -EMSGSIZE;
	record = memdup_user(buf, len);
	if (IS_ERR(record))
		return PTR_ERR(record);
	/* MSG_NOSIGNAL: a closed peer must not raise SIGPIPE on the host process. */
	while ((ret = host_syscall(__NR_sendto, fd, record, len, MSG_NOSIGNAL,
				   NULL, 0)) == -EAGAIN &&
	       !(file->f_flags & O_NONBLOCK)) {
		ret = agent_wait_host(fd, EPOLLOUT);
		if (ret)
			break;
	}
	kfree(record);
	return ret;
}

static __poll_t agent_poll(struct file *file, poll_table *wait)
{
	poll_wait(file, &agent_wait, wait);
	return agent_host_poll((long)file->private_data);
}

static int agent_release(struct inode *inode, struct file *file)
{
	host_syscall(__NR_close, (long)file->private_data);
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
	long fd;
	int ret;

	while ((fd = host_syscall(__NR_accept4, agent_listener, NULL, NULL,
				  SOCK_NONBLOCK | SOCK_CLOEXEC)) == -EAGAIN &&
	       !(file->f_flags & O_NONBLOCK)) {
		ret = agent_wait_host(agent_listener, EPOLLIN);
		if (ret)
			return ret;
	}
	if (fd < 0)
		return fd;
	ret = agent_host_async(fd);
	if (!ret)
		ret = anon_inode_getfd("[gflux-agent]", &agent_connection_fops,
				       (void *)fd,
				       O_RDWR | O_CLOEXEC |
					       (file->f_flags & O_NONBLOCK));
	if (ret < 0)
		host_syscall(__NR_close, fd);
	return ret;
}

static long agent_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return cmd == GFLUX_AGENT_ACCEPT ? agent_accept(file) : -ENOTTY;
}

static __poll_t agent_listener_poll(struct file *file, poll_table *wait)
{
	poll_wait(file, &agent_wait, wait);
	return agent_host_poll(agent_listener) & (EPOLLIN | EPOLLERR | EPOLLHUP);
}

/* One agent owns the listener; a later opener cannot take its connections. */
static int agent_open(struct inode *inode, struct file *file)
{
	int ret;

	if (agent_listener < 0)
		return -ENODEV;
	if (atomic_xchg(&agent_opened, 1))
		return -EBUSY;
	ret = agent_host_async(agent_listener);
	if (ret < 0)
		atomic_set(&agent_opened, 0);
	return ret;
}

/* The listener closes with its agent, so the runtime sees refused connections. */
static int agent_listener_release(struct inode *inode, struct file *file)
{
	host_syscall(__NR_close, agent_listener);
	agent_listener = -1;
	return 0;
}

static const struct file_operations agent_listener_fops = {
	.owner = THIS_MODULE,
	.open = agent_open,
	.unlocked_ioctl = agent_ioctl,
	.poll = agent_listener_poll,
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
