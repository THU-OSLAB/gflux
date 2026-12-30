// SPDX-License-Identifier: GPL-2.0
/*
 * gflux console driver
 *
 * Provides the early printk console (via host diagnostics fd) and the boot
 * stdio surface: either a single TTY backed by host fds 0/1 when host stdin
 * is a terminal, or anon-inode wrappers over host fds 0/1/2 with an
 * interrupt-driven kfifo for non-blocking stdin.
 */

#define pr_fmt(fmt) "gflux_cons: " fmt

#include <linux/anon_inodes.h>
#include <linux/cache.h>
#include <linux/console.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kfifo.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/syscalls.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include "drivers/tty/tty.h"
#include <asm/console.h>
#include <asm/event.h>
#include <asm/host_call.h>
#include <asm/host_entry.h>

#define GFLUX_CONS_INPUT_SIZE	4096
#define GFLUX_CONS_TTY_NAME	"fluxcons"

enum gflux_cons_input_state {
	GFLUX_INPUT_IDLE = 0,	/* host fd drained to EAGAIN */
	GFLUX_INPUT_PENDING,	/* fifo filled before EAGAIN; reader must resume drain */
	GFLUX_INPUT_EOF,	/* host fd reached EOF or error */
};

/*
 * SPSC stdin buffer bridging IRQ-context host readiness events to blocking
 * guest reads.
 *
 * Locking invariants:
 *   - @read_lock serializes concurrent process-context readers (kfifo consumer).
 *   - @drain_lock (irqsave) serializes IRQ-context event drains and
 *     process-context resume drains (kfifo producer) and owns @state updates.
 *   - Reader and writer/IRQ fields live on distinct cachelines under SMP.
 */
struct gflux_cons_input_buf {
	int host_fd;
	int vector;

	struct mutex read_lock;
	wait_queue_head_t read_waitq;

	spinlock_t drain_lock ____cacheline_aligned_in_smp;
	enum gflux_cons_input_state state;
	DECLARE_KFIFO(fifo, u8, GFLUX_CONS_INPUT_SIZE);
};

/* Private data for non-TTY boot stdio files (fds 0..2); only fd 0 owns @input. */
struct gflux_cons_file_ctx {
	int host_fd;
	struct gflux_cons_input_buf *input;
};

/*
 * Single boot terminal session backed by host fds 0 (stdin/ioctl) and 1
 * (stdout). Initialized once in gflux_cons_init(); tty_port serializes
 * activate/shutdown.
 */
struct gflux_cons_tty_session {
	struct tty_port port;
	int input_vector;
	struct work_struct resize_work;
};

static struct gflux_cons_tty_session gflux_cons_tty0;
static struct tty_driver *gflux_cons_tty_driver;
static struct file_operations gflux_cons_tty_file_fops;
static long (*gflux_cons_tty_default_ioctl)(struct file *, unsigned int,
					    unsigned long);

/* Event callbacks run in guest IRQ context, so bound host fds must never block. */
static bool gflux_cons_set_nonblock(int host_fd)
{
	long flags = host_fcntl(host_fd, F_GETFL, 0);

	return flags >= 0 && host_fcntl(host_fd, F_SETFL, flags | O_NONBLOCK) >= 0;
}

/*
 * Drain readable bytes from @input->host_fd into @input->fifo.
 * Called from guest IRQ context (host event handler) and from process context
 * when a reader frees space after GFLUX_INPUT_PENDING.
 */
static void gflux_cons_input_drain(void *data)
{
	struct gflux_cons_input_buf *input = data;
	u8 buf[256];
	bool wake = false;
	unsigned long flags;

	spin_lock_irqsave(&input->drain_lock, flags);
	for (;;) {
		unsigned int room = kfifo_avail(&input->fifo);
		long ret;

		if (!room) {
			WRITE_ONCE(input->state, GFLUX_INPUT_PENDING);
			break;
		}

		ret = host_read(input->host_fd, buf, min_t(size_t, room, sizeof(buf)));
		if (ret == -EINTR)
			continue;
		if (ret == -EAGAIN) {
			WRITE_ONCE(input->state, GFLUX_INPUT_IDLE);
			break;
		}
		if (ret <= 0) {
			WRITE_ONCE(input->state, GFLUX_INPUT_EOF);
			wake = true;
			break;
		}

		kfifo_in(&input->fifo, buf, (unsigned int)ret);
		wake = true;
	}
	spin_unlock_irqrestore(&input->drain_lock, flags);

	if (wake)
		wake_up_interruptible(&input->read_waitq);
}

static struct gflux_cons_input_buf *gflux_cons_input_create(int host_fd)
{
	struct gflux_cons_input_buf *input;
	int vector;

	input = kzalloc(sizeof(*input), GFP_KERNEL);
	if (!input)
		return ERR_PTR(-ENOMEM);

	input->host_fd = host_fd;
	input->vector = -1;
	mutex_init(&input->read_lock);
	init_waitqueue_head(&input->read_waitq);
	spin_lock_init(&input->drain_lock);
	INIT_KFIFO(input->fifo);

	if (!gflux_cons_set_nonblock(host_fd)) {
		pr_warn("stdin fd %d cannot be made non-blocking; input disabled\n",
			host_fd);
		return input;
	}

	vector = gflux_host_event_register(host_fd, POLLIN | POLLHUP | POLLERR,
					   gflux_cons_input_drain, input);
	if (vector < 0)
		pr_warn("stdin fd %d has no host events (%d); input disabled\n",
			host_fd, vector);
	else
		input->vector = vector;
	return input;
}

static void gflux_cons_input_destroy(struct gflux_cons_input_buf *input)
{
	if (input->vector >= 0)
		gflux_host_event_unbind(input->host_fd);
	kfree(input);
}

static ssize_t gflux_cons_file_read(struct file *file, char __user *buf,
				    size_t len, loff_t *ppos)
{
	struct gflux_cons_file_ctx *ctx = file->private_data;
	struct gflux_cons_input_buf *input = ctx->input;
	unsigned int copied = 0;
	int ret;

	if (!input)
		return -EBADF;
	if (!len)
		return 0;

	if (mutex_lock_interruptible(&input->read_lock))
		return -ERESTARTSYS;

	ret = wait_event_interruptible(input->read_waitq,
				       !kfifo_is_empty(&input->fifo) ||
				       READ_ONCE(input->state) == GFLUX_INPUT_EOF);
	if (ret < 0) {
		mutex_unlock(&input->read_lock);
		return ret;
	}

	ret = kfifo_to_user(&input->fifo, buf,
			    min_t(size_t, len, GFLUX_CONS_INPUT_SIZE), &copied);
	if (copied > 0) {
		if (READ_ONCE(input->state) == GFLUX_INPUT_PENDING)
			gflux_cons_input_drain(input);
		mutex_unlock(&input->read_lock);
		return (ssize_t)copied;
	}

	mutex_unlock(&input->read_lock);
	return ret < 0 ? ret : 0;
}

static ssize_t gflux_cons_file_write(struct file *file, const char __user *buf,
				     size_t len, loff_t *ppos)
{
	struct gflux_cons_file_ctx *ctx = file->private_data;
	char data[512];
	size_t done = 0;

	while (done < len) {
		size_t n = min(len - done, sizeof(data));
		size_t missing = copy_from_user(data, buf + done, n);
		long ret;

		if (n == missing)
			return done ? (ssize_t)done : -EFAULT;
		ret = host_write(ctx->host_fd, data, n - missing);
		if (ret <= 0)
			return done ? (ssize_t)done : ret;
		done += ret;
		if (ret != n)
			break;
	}
	return done;
}

static long gflux_cons_file_ioctl(struct file *file, unsigned int cmd,
				  unsigned long arg)
{
	struct gflux_cons_file_ctx *ctx = file->private_data;
	void __user *user = (void __user *)arg;
	union {
		int available;
		struct termios settings;
		struct winsize size;
	} value = {};
	bool from_user = false;
	size_t bytes;
	long ret;

	/* Forward only legacy ioctls with known host-compatible wire layouts. */
	switch (cmd) {
	case FIONREAD:
		bytes = sizeof(value.available);
		break;
	case TCSETS:
	case TCSETSW:
	case TCSETSF:
		from_user = true;
		fallthrough;
	case TCGETS:
		bytes = sizeof(value.settings);
		break;
	case TIOCSWINSZ:
		from_user = true;
		fallthrough;
	case TIOCGWINSZ:
		bytes = sizeof(value.size);
		break;
	default:
		return -ENOTTY;
	}

	if (from_user && copy_from_user(&value, user, bytes))
		return -EFAULT;
	ret = host_ioctl(ctx->host_fd, cmd, (unsigned long)&value);
	if (ret < 0)
		return ret;
	if (!from_user && copy_to_user(user, &value, bytes))
		return -EFAULT;
	return ret;
}

static __poll_t gflux_cons_file_poll(struct file *file,
				     struct poll_table_struct *wait)
{
	struct gflux_cons_file_ctx *ctx = file->private_data;
	struct pollfd pfd = {
		.fd = ctx->host_fd,
		.events = POLLIN | POLLOUT | POLLPRI | POLLERR | POLLHUP,
	};

	if (ctx->input) {
		struct gflux_cons_input_buf *input = ctx->input;
		__poll_t mask = 0;

		poll_wait(file, &input->read_waitq, wait);
		if (!kfifo_is_empty(&input->fifo))
			mask |= EPOLLIN;
		if (READ_ONCE(input->state) == GFLUX_INPUT_EOF)
			mask |= EPOLLHUP;
		return mask;
	}

	return host_poll(&pfd, 1, 0) < 0 ? EPOLLERR : (__poll_t)pfd.revents;
}

static int gflux_cons_file_release(struct inode *inode, struct file *file)
{
	struct gflux_cons_file_ctx *ctx = file->private_data;

	if (ctx) {
		if (ctx->input)
			gflux_cons_input_destroy(ctx->input);
		kfree(ctx);
		file->private_data = NULL;
	}
	return 0;
}

static const struct file_operations gflux_cons_file_fops = {
	.read = gflux_cons_file_read,
	.write = gflux_cons_file_write,
	.unlocked_ioctl = gflux_cons_file_ioctl,
	.poll = gflux_cons_file_poll,
	.release = gflux_cons_file_release,
};

static struct file *gflux_cons_file_wrap(int host_fd, const char *name,
					 int flags, bool pump_input)
{
	struct gflux_cons_file_ctx *ctx;
	struct file *file;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);

	ctx->host_fd = host_fd;
	if (pump_input) {
		ctx->input = gflux_cons_input_create(host_fd);
		if (IS_ERR(ctx->input)) {
			long ret = PTR_ERR(ctx->input);

			kfree(ctx);
			return ERR_PTR(ret);
		}
	}

	file = anon_inode_getfile(name, &gflux_cons_file_fops, ctx, flags);
	if (IS_ERR(file)) {
		if (ctx->input)
			gflux_cons_input_destroy(ctx->input);
		kfree(ctx);
	}
	return file;
}

/* --- Boot TTY session (host fds 0/1) --- */

static void gflux_cons_tty_stop_input(void)
{
	if (gflux_cons_tty0.input_vector >= 0) {
		gflux_host_event_unbind(0);
		gflux_cons_tty0.input_vector = -1;
	}
	cancel_work_sync(&gflux_cons_tty0.resize_work);
}

/* Process context only: tty_do_resize() acquires tty->winsize_mutex. */
static void gflux_cons_tty_sync_winsize(struct tty_struct *tty)
{
	struct winsize ws;

	if (host_ioctl(0, TIOCGWINSZ, (unsigned long)&ws) >= 0)
		tty_do_resize(tty, &ws);
}

static void gflux_cons_tty_resize_work(struct work_struct *work)
{
	struct tty_struct *tty = tty_port_tty_get(&gflux_cons_tty0.port);

	if (!tty)
		return;
	gflux_cons_tty_sync_winsize(tty);
	tty_kref_put(tty);
}

/*
 * Sync the host PTY size on demand before TIOCGWINSZ reads tty->winsize so
 * callers observe host-side resizes immediately without background polling.
 */
static long gflux_cons_tty_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	if (cmd == TIOCGWINSZ) {
		struct tty_file_private *fp = file->private_data;

		if (fp && fp->tty)
			gflux_cons_tty_sync_winsize(fp->tty);
	}
	return gflux_cons_tty_default_ioctl(file, cmd, arg);
}

/* Guest IRQ context: feed host PTY bytes into the tty flip buffer. */
static void gflux_cons_tty_input_event(void *data)
{
	u8 buf[256];

	schedule_work(&gflux_cons_tty0.resize_work);
	for (;;) {
		long ret = host_read(0, buf, sizeof(buf));
		size_t inserted;

		if (ret == -EINTR)
			continue;
		if (ret == -EAGAIN)
			break;
		if (ret <= 0) {
			tty_port_tty_hangup(&gflux_cons_tty0.port, false);
			break;
		}

		inserted = tty_insert_flip_string(&gflux_cons_tty0.port, buf,
						  (size_t)ret);
		tty_flip_buffer_push(&gflux_cons_tty0.port);
		if (inserted != (size_t)ret) {
			pr_warn_ratelimited("input buffer full; dropped %zu bytes\n",
					    (size_t)ret - inserted);
			break;
		}
	}
}

static int gflux_cons_tty_port_activate(struct tty_port *port,
					struct tty_struct *tty)
{
	struct termios host_termios = {};
	long ret;

	ret = host_ioctl(0, TCGETS, (unsigned long)&host_termios);
	if (ret >= 0 && !(host_termios.c_lflag & ICANON) &&
	    !(host_termios.c_oflag & OPOST))
		tty->termios.c_lflag |= ECHO;

	gflux_cons_tty_sync_winsize(tty);
	gflux_cons_tty0.input_vector = -1;
	if (!gflux_cons_set_nonblock(0)) {
		pr_warn("console stdin cannot be made non-blocking; input disabled\n");
		return 0;
	}

	ret = gflux_host_event_register(0, POLLIN | POLLHUP | POLLERR,
					gflux_cons_tty_input_event, NULL);
	if (ret < 0)
		pr_warn("console input events unavailable (%ld); input disabled\n",
			ret);
	else
		gflux_cons_tty0.input_vector = (int)ret;
	return 0;
}

static void gflux_cons_tty_port_shutdown(struct tty_port *port)
{
	gflux_cons_tty_stop_input();
}

static const struct tty_port_operations gflux_cons_tty_port_ops = {
	.activate = gflux_cons_tty_port_activate,
	.shutdown = gflux_cons_tty_port_shutdown,
};

static int gflux_cons_tty_install(struct tty_driver *driver,
				  struct tty_struct *tty)
{
	if (tty->index != 0)
		return -ENODEV;
	return tty_port_install(&gflux_cons_tty0.port, driver, tty);
}

static void gflux_cons_tty_cleanup(struct tty_struct *tty)
{
	gflux_cons_tty_stop_input();
}

static int gflux_cons_tty_open(struct tty_struct *tty, struct file *file)
{
	return tty_port_open(&gflux_cons_tty0.port, tty, file);
}

static void gflux_cons_tty_close(struct tty_struct *tty, struct file *file)
{
	tty_port_close(&gflux_cons_tty0.port, tty, file);
}

static void gflux_cons_tty_hangup(struct tty_struct *tty)
{
	tty_port_hangup(&gflux_cons_tty0.port);
}

static unsigned int gflux_cons_tty_write_room(struct tty_struct *tty)
{
	return GFLUX_CONS_INPUT_SIZE;
}

static ssize_t gflux_cons_tty_write(struct tty_struct *tty, const u8 *buf,
				    size_t count)
{
	size_t off = 0;

	while (off < count) {
		long ret = host_write(1, buf + off, count - off);

		if (ret < 0)
			return off ? (ssize_t)off : (ssize_t)ret;
		if (ret == 0)
			break;
		off += (size_t)ret;
	}
	return (ssize_t)off;
}

static int gflux_cons_tty_resize(struct tty_struct *tty, struct winsize *ws)
{
	int err = tty_do_resize(tty, ws);
	long ret;

	if (err < 0)
		return err;
	ret = host_ioctl(0, TIOCSWINSZ, (unsigned long)ws);
	return ret < 0 ? (int)ret : 0;
}

static const struct tty_operations gflux_cons_tty_ops = {
	.install = gflux_cons_tty_install,
	.cleanup = gflux_cons_tty_cleanup,
	.open = gflux_cons_tty_open,
	.close = gflux_cons_tty_close,
	.hangup = gflux_cons_tty_hangup,
	.write_room = gflux_cons_tty_write_room,
	.write = gflux_cons_tty_write,
	.resize = gflux_cons_tty_resize,
};

static struct file *gflux_cons_tty_file_open(int flags)
{
	struct path root;
	struct inode *inode;
	struct file *file;
	dev_t dev = MKDEV(gflux_cons_tty_driver->major,
			  gflux_cons_tty_driver->minor_start);
	int ret;

	get_fs_root(current->fs, &root);
	inode = new_inode_pseudo(root.dentry->d_sb);
	if (!inode) {
		path_put(&root);
		return ERR_PTR(-ENOMEM);
	}

	inode->i_ino = get_next_ino();
	init_special_inode(inode, S_IFCHR | 0600, dev);
	file = alloc_file_pseudo(inode, root.mnt, GFLUX_CONS_TTY_NAME, flags,
				 &gflux_cons_tty_file_fops);
	path_put(&root);
	if (IS_ERR(file))
		return file;

	ret = file->f_op->open(file_inode(file), file);
	if (ret < 0) {
		fput(file);
		return ERR_PTR(ret);
	}
	return file;
}

static int gflux_cons_install_files(struct file *files[3])
{
	int ret = 0, fd;

	for (fd = 0; fd < 3; fd++) {
		ret = replace_fd((unsigned int)fd, files[fd], 0);
		if (ret < 0) {
			pr_err("failed to install stdio fd %d: %d\n", fd, ret);
			break;
		}
	}
	for (fd = 0; fd < 3; fd++) {
		if (files[fd])
			fput(files[fd]);
	}
	return ret;
}

static int gflux_cons_install_tty_files(void)
{
	static const int flags[3] = {
		O_RDONLY | O_CLOEXEC,
		O_WRONLY | O_CLOEXEC | O_NOCTTY,
		O_WRONLY | O_CLOEXEC | O_NOCTTY,
	};
	struct file *files[3] = {};
	int ret, fd;

	ret = ksys_setsid();
	if (ret < 0 && ret != -EPERM)
		return ret;

	for (fd = 0; fd < 3; fd++) {
		files[fd] = gflux_cons_tty_file_open(flags[fd]);
		if (IS_ERR(files[fd])) {
			ret = PTR_ERR(files[fd]);
			files[fd] = NULL;
			while (fd-- > 0)
				fput(files[fd]);
			return ret;
		}
	}
	return gflux_cons_install_files(files);
}

/*
 * Install fds 0..2 for PID 1 before spawning the guest init workload. Uses
 * the TTY driver when host fd 0 is a terminal, otherwise anon-inode wrappers.
 */
int gflux_cons_install_boot_stdio(void)
{
	static const char *const names[3] = {
		"gflux-boot-stdin", "gflux-boot-stdout", "gflux-boot-stderr",
	};
	static const int oflags[3] = {
		O_RDONLY | O_CLOEXEC, O_WRONLY | O_CLOEXEC, O_WRONLY | O_CLOEXEC,
	};
	struct file *stdio[3] = {};
	struct winsize ws;
	int ret, fd;

	if (gflux_cons_tty_driver &&
	    host_ioctl(0, TIOCGWINSZ, (unsigned long)&ws) >= 0 &&
	    gflux_cons_install_tty_files() >= 0)
		return 0;

	for (fd = 0; fd < 3; fd++) {
		stdio[fd] = gflux_cons_file_wrap(fd, names[fd], oflags[fd],
						 fd == 0);
		if (IS_ERR(stdio[fd])) {
			ret = PTR_ERR(stdio[fd]);
			stdio[fd] = NULL;
			while (fd-- > 0)
				fput(stdio[fd]);
			return ret;
		}
	}
	return gflux_cons_install_files(stdio);
}

/* --- Early printk console and TTY driver registration --- */

static void gflux_cons0_write(struct console *con, const char *str, unsigned len)
{
	gflux_print(str, len);
}

static struct console gflux_cons0 = {
	.name = "gflux_cons",
	.write = gflux_cons0_write,
	.flags = CON_PRINTBUFFER,
	.index = -1,
};

/* Registered first in setup_arch() so early panics reach the host. */
void __init gflux_cons_register(void)
{
	register_console(&gflux_cons0);
}

static int __init gflux_cons_init(void)
{
	int ret;

	gflux_cons_tty_driver =
		tty_alloc_driver(1, TTY_DRIVER_DYNAMIC_DEV | TTY_DRIVER_REAL_RAW);
	if (IS_ERR(gflux_cons_tty_driver))
		return PTR_ERR(gflux_cons_tty_driver);

	gflux_cons_tty_driver->driver_name = GFLUX_CONS_TTY_NAME;
	gflux_cons_tty_driver->name = GFLUX_CONS_TTY_NAME;
	gflux_cons_tty_driver->type = TTY_DRIVER_TYPE_CONSOLE;
	gflux_cons_tty_driver->subtype = SYSTEM_TYPE_CONSOLE;
	gflux_cons_tty_driver->init_termios = tty_std_termios;
	gflux_cons_tty_driver->init_termios.c_lflag &= ~ECHO;
	tty_set_operations(gflux_cons_tty_driver, &gflux_cons_tty_ops);

	tty_default_fops(&gflux_cons_tty_file_fops);
	gflux_cons_tty_default_ioctl = gflux_cons_tty_file_fops.unlocked_ioctl;
	gflux_cons_tty_file_fops.unlocked_ioctl = gflux_cons_tty_ioctl;

	gflux_cons_tty0.input_vector = -1;
	INIT_WORK(&gflux_cons_tty0.resize_work, gflux_cons_tty_resize_work);
	tty_port_init(&gflux_cons_tty0.port);
	gflux_cons_tty0.port.ops = &gflux_cons_tty_port_ops;

	ret = tty_register_driver(gflux_cons_tty_driver);
	if (ret < 0) {
		tty_port_destroy(&gflux_cons_tty0.port);
		tty_driver_kref_put(gflux_cons_tty_driver);
		gflux_cons_tty_driver = NULL;
		return ret;
	}
	return 0;
}
device_initcall(gflux_cons_init);
