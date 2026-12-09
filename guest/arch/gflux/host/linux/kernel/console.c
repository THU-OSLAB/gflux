// SPDX-License-Identifier: GPL-2.0
/*
 * gflux console driver
 *
 * This provides a printk console plus session-backed stdio/tty surfaces.
 */

#define pr_fmt(fmt) "gflux_cons: " fmt

#include "../syscall.h"
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/console.h>
#include <linux/anon_inodes.h>
#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/limits.h>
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
#include "drivers/tty/tty.h"
#include <asm/host_ops.h>
#include <asm/console.h>
#include <asm/syscalls.h>
#include <asm/unistd.h>

#define GFLUX_CONSOLE_INPUT_BUF_SIZE 4096
#define GFLUX_CONSOLE_EOF_SLEEP_MS 100
#define GFLUX_CONS_TTY_NAME "fluxcons"

static const long gflux_cons_boot_fds[3] = { 0, 1, 2 };
static DEFINE_MUTEX(gflux_cons_tty_lock);
static struct tty_driver *gflux_cons_tty_driver;
static struct file_operations gflux_cons_tty_file_fops;

struct gflux_cons_input_buf;
struct gflux_cons_tty_session;

struct gflux_cons_file_ctx {
	long host_fd;
	bool close_on_release;
	struct gflux_cons_input_buf *input;
};

struct gflux_cons_input_buf {
	long host_fd;
	struct task_struct *thread;
	spinlock_t lock;
	wait_queue_head_t read_waitq;
	wait_queue_head_t space_waitq;
	u8 buf[GFLUX_CONSOLE_INPUT_BUF_SIZE];
	unsigned int head;
	unsigned int tail;
	unsigned int count;
	bool eof;
};

/* The one terminal session: the host process's own stdio when fd 0 is a tty. */
struct gflux_cons_tty_session {
	struct tty_port port;
	struct task_struct *input_thread;
	long stdin_fd;
	long stdout_fd;
	long stderr_fd;
	unsigned long next_winsize_check;
};

static struct gflux_cons_tty_session gflux_cons_tty0;
static bool gflux_cons_tty0_ready; /* protected by gflux_cons_tty_lock */

static int gflux_cons_install_files(struct file *files[3]);

static size_t gflux_cons_input_copy_to_user(struct gflux_cons_input_buf *input,
					   char __user *buf, size_t len)
{
	size_t copied = 0;

	while (copied < len) {
		size_t chunk;
		unsigned int tail;

		spin_lock(&input->lock);
		if (!input->count) {
			spin_unlock(&input->lock);
			break;
		}

		tail = input->tail;
		chunk = min_t(size_t, len - copied, input->count);
		chunk = min_t(size_t, chunk,
			      GFLUX_CONSOLE_INPUT_BUF_SIZE - tail);
		spin_unlock(&input->lock);

		if (copy_to_user(buf + copied, input->buf + tail, chunk))
			break;

		spin_lock(&input->lock);
		input->tail =
			(input->tail + chunk) % GFLUX_CONSOLE_INPUT_BUF_SIZE;
		input->count -= (unsigned int)chunk;
		spin_unlock(&input->lock);
		wake_up_interruptible(&input->space_waitq);
		copied += chunk;
	}

	return copied;
}

static int gflux_cons_input_thread_fn(void *arg)
{
	struct gflux_cons_input_buf *input = arg;
	u8 buf[256];

	while (!kthread_should_stop()) {
		long ret;
		struct pollfd pfd = {
			.fd = (int)input->host_fd,
			.events = POLLIN,
		};

		ret = host_syscall(__NR_poll, &pfd, 1, 0);
		if (ret <= 0 || !(pfd.revents & POLLIN)) {
			schedule_timeout_interruptible(
				msecs_to_jiffies(GFLUX_CONSOLE_EOF_SLEEP_MS));
			continue;
		}

		ret = host_syscall(__NR_read, input->host_fd, buf, sizeof(buf));
		if (ret > 0) {
			size_t off = 0;

			while (off < (size_t)ret) {
				size_t chunk;

				wait_event_interruptible(
					input->space_waitq,
					kthread_should_stop() ||
						input->count <
							GFLUX_CONSOLE_INPUT_BUF_SIZE);
				if (kthread_should_stop())
					break;

				spin_lock(&input->lock);
				chunk = min_t(size_t, (size_t)ret - off,
					      GFLUX_CONSOLE_INPUT_BUF_SIZE -
						      input->count);
				chunk = min_t(size_t, chunk,
					      GFLUX_CONSOLE_INPUT_BUF_SIZE -
						      input->head);
				memcpy(input->buf + input->head, buf + off,
				       chunk);
				input->head = (input->head + chunk) %
					      GFLUX_CONSOLE_INPUT_BUF_SIZE;
				input->count += (unsigned int)chunk;
				spin_unlock(&input->lock);
				wake_up_interruptible(&input->read_waitq);
				off += chunk;
			}
			continue;
		}

		if (ret == 0) {
			spin_lock(&input->lock);
			input->eof = true;
			spin_unlock(&input->lock);
			wake_up_interruptible(&input->read_waitq);
		}

		schedule_timeout_interruptible(
			msecs_to_jiffies(GFLUX_CONSOLE_EOF_SLEEP_MS));
	}

	return 0;
}

static struct gflux_cons_input_buf *gflux_cons_input_buf_create(long host_fd)
{
	struct gflux_cons_input_buf *input;

	input = kzalloc(sizeof(*input), GFP_KERNEL);
	if (!input)
		return ERR_PTR(-ENOMEM);

	input->host_fd = host_fd;
	spin_lock_init(&input->lock);
	init_waitqueue_head(&input->read_waitq);
	init_waitqueue_head(&input->space_waitq);
	input->thread =
		kthread_run(gflux_cons_input_thread_fn, input, "gflux_cons_in");
	if (IS_ERR(input->thread)) {
		long ret = PTR_ERR(input->thread);

		kfree(input);
		return ERR_PTR(ret);
	}

	return input;
}

static ssize_t gflux_cons_file_read(struct file *file, char __user *buf,
				   size_t len, loff_t *ppos)
{
	struct gflux_cons_file_ctx *file_ctx = file->private_data;
	struct gflux_cons_input_buf *input;
	char data[512];
	size_t copied;
	long ret;

	if (!file_ctx || file_ctx->host_fd < 0)
		return -EBADF;

	input = file_ctx->input;
	if (input) {
		if (len == 0)
			return 0;

		ret = wait_event_interruptible(input->read_waitq,
					       input->count > 0 || input->eof);
		if (ret < 0)
			return ret;

		copied = gflux_cons_input_copy_to_user(input, buf, len);
		if (copied > 0)
			return (ssize_t)copied;
		if (input->eof)
			return 0;
		return -EFAULT;
	}

	ret = host_syscall(__NR_read, file_ctx->host_fd, data, min(len, sizeof(data)));
	if (ret <= 0)
		return ret;
	copied = ret - copy_to_user(buf, data, ret);
	return copied ? (ssize_t)copied : -EFAULT;
}

static ssize_t gflux_cons_file_write(struct file *file, const char __user *buf,
				    size_t len, loff_t *ppos)
{
	struct gflux_cons_file_ctx *file_ctx = file->private_data;
	char data[512];
	size_t done = 0;

	if (!file_ctx || file_ctx->host_fd < 0)
		return -EBADF;

	while (done < len) {
		size_t n = min(len - done, sizeof(data));
		size_t missing = copy_from_user(data, buf + done, n);
		long ret;

		if (n == missing)
			return done ? (ssize_t)done : -EFAULT;
		ret = host_syscall(__NR_write, file_ctx->host_fd, data, n - missing);
		if (ret <= 0)
			return done ? (ssize_t)done : ret;
		done += ret;
		if (ret != n)
			break;
	}
	return done;
}

static void gflux_cons_write_host(long host_fd, const char *buf, size_t len)
{
	size_t off = 0;

	if (host_fd < 0 || !buf)
		return;

	while (off < len) {
		long ret =
			host_syscall(__NR_write, host_fd, buf + off, len - off);

		if (ret <= 0)
			break;
		off += (size_t)ret;
	}
}

static bool gflux_cons_host_fd_needs_crlf(long host_fd)
{
	struct termios host_termios = {};

	if (host_syscall(__NR_ioctl, host_fd, TCGETS, &host_termios) < 0)
		return false;

	return (host_termios.c_oflag & (OPOST | ONLCR)) !=
	       (OPOST | ONLCR);
}

static void gflux_cons_write_host_crlf(long host_fd, const char *buf,
				      size_t len, bool *last_was_cr)
{
	size_t start = 0;
	size_t i;

	for (i = 0; i < len; i++) {
		bool preceded_by_cr;

		if (buf[i] != '\n')
			continue;

		preceded_by_cr = i ? buf[i - 1] == '\r' : *last_was_cr;
		if (preceded_by_cr)
			continue;

		gflux_cons_write_host(host_fd, buf + start, i - start);
		gflux_cons_write_host(host_fd, "\r\n", 2);
		start = i + 1;
	}

	gflux_cons_write_host(host_fd, buf + start, len - start);
	if (len)
		*last_was_cr = buf[len - 1] == '\r';
}

static struct gflux_cons_tty_session *
gflux_cons_tty_session_from_port(struct tty_port *port)
{
	return container_of(port, struct gflux_cons_tty_session, port);
}

static void gflux_cons_tty_session_stop_input(struct gflux_cons_tty_session *sess)
{
	if (!sess->input_thread)
		return;

	kthread_stop(sess->input_thread);
	sess->input_thread = NULL;
}

static void gflux_cons_tty_sync_host_winsize(struct gflux_cons_tty_session *sess)
{
	struct tty_struct *tty;
	struct winsize ws;
	long ret;

	if (time_before(jiffies, sess->next_winsize_check))
		return;
	sess->next_winsize_check =
		jiffies + msecs_to_jiffies(GFLUX_CONSOLE_EOF_SLEEP_MS);

	ret = host_syscall(__NR_ioctl, sess->stdin_fd, TIOCGWINSZ, &ws);
	if (ret < 0)
		return;

	tty = tty_port_tty_get(&sess->port);
	if (!tty)
		return;
	tty_do_resize(tty, &ws);
	tty_kref_put(tty);
}

static int gflux_cons_tty_input_thread_fn(void *arg)
{
	struct gflux_cons_tty_session *sess = arg;
	u8 buf[256];

	while (!kthread_should_stop()) {
		struct pollfd pfd = {
			.fd = (int)sess->stdin_fd,
			.events = POLLIN | POLLHUP | POLLERR,
		};
		long ret;

		gflux_cons_tty_sync_host_winsize(sess);

		ret = host_syscall(__NR_poll, &pfd, 1, 0);
		if (ret <= 0) {
			schedule_timeout_interruptible(
				msecs_to_jiffies(GFLUX_CONSOLE_EOF_SLEEP_MS));
			continue;
		}

		if (pfd.revents & (POLLHUP | POLLERR)) {
			tty_port_tty_hangup(&sess->port, false);
			break;
		}

		if (!(pfd.revents & POLLIN))
			continue;

		ret = host_syscall(__NR_read, sess->stdin_fd, buf, sizeof(buf));
		if (ret > 0) {
			tty_insert_flip_string(&sess->port, buf, (size_t)ret);
			tty_flip_buffer_push(&sess->port);
			continue;
		}

		if (ret == 0)
			tty_port_tty_hangup(&sess->port, false);

		schedule_timeout_interruptible(
			msecs_to_jiffies(GFLUX_CONSOLE_EOF_SLEEP_MS));
	}

	return 0;
}

static int gflux_cons_tty_port_activate(struct tty_port *port,
				       struct tty_struct *tty)
{
	struct gflux_cons_tty_session *sess =
		gflux_cons_tty_session_from_port(port);
	struct termios host_termios = {};
	struct winsize ws;
	long ret;

	ret = host_syscall(__NR_ioctl, sess->stdin_fd, TCGETS,
			   &host_termios);
	if (ret >= 0 && !(host_termios.c_lflag & ICANON) &&
	    !(host_termios.c_oflag & OPOST))
		tty->termios.c_lflag |= ECHO;

	ret = host_syscall(__NR_ioctl, sess->stdin_fd, TIOCGWINSZ, &ws);
	if (ret >= 0)
		tty_do_resize(tty, &ws);

	sess->input_thread = kthread_run(gflux_cons_tty_input_thread_fn, sess,
					 "gflux_cons_tty");
	if (IS_ERR(sess->input_thread)) {
		ret = PTR_ERR(sess->input_thread);
		sess->input_thread = NULL;
		return (int)ret;
	}

	return 0;
}

static void gflux_cons_tty_port_shutdown(struct tty_port *port)
{
	struct gflux_cons_tty_session *sess =
		gflux_cons_tty_session_from_port(port);

	gflux_cons_tty_session_stop_input(sess);
}

static const struct tty_port_operations gflux_cons_tty_port_ops = {
	.activate = gflux_cons_tty_port_activate,
	.shutdown = gflux_cons_tty_port_shutdown,
};

static bool gflux_cons_tty_host_fd_is_tty(long host_fd)
{
	struct winsize ws;

	return host_syscall(__NR_ioctl, host_fd, TIOCGWINSZ, &ws) >= 0;
}

static void gflux_cons_tty_session_init(struct gflux_cons_tty_session *sess,
				       const long fds[3])
{
	sess->stdin_fd = fds[0];
	sess->stdout_fd = fds[1];
	sess->stderr_fd = fds[2];
	tty_port_init(&sess->port);
	sess->port.ops = &gflux_cons_tty_port_ops;
}



static void gflux_cons_tty_session_prepare_boot(void)
{
	mutex_lock(&gflux_cons_tty_lock);
	if (!gflux_cons_tty0_ready) {
		gflux_cons_tty_session_init(&gflux_cons_tty0, gflux_cons_boot_fds);
		gflux_cons_tty0_ready = true;
	}
	mutex_unlock(&gflux_cons_tty_lock);
}

static int gflux_cons_tty_install(struct tty_driver *driver,
				 struct tty_struct *tty)
{
	struct gflux_cons_tty_session *sess = NULL;

	mutex_lock(&gflux_cons_tty_lock);
	if (gflux_cons_tty0_ready)
		sess = &gflux_cons_tty0;
	mutex_unlock(&gflux_cons_tty_lock);
	if (!sess)
		return -ENODEV;

	tty->driver_data = sess;
	return tty_port_install(&sess->port, driver, tty);
}

static void gflux_cons_tty_cleanup(struct tty_struct *tty)
{
	struct gflux_cons_tty_session *sess = tty->driver_data;

	tty->driver_data = NULL;
	if (sess)
		gflux_cons_tty_session_stop_input(sess);
}

static int gflux_cons_tty_open(struct tty_struct *tty, struct file *file)
{
	struct gflux_cons_tty_session *sess = tty->driver_data;

	if (!sess)
		return -ENODEV;

	return tty_port_open(&sess->port, tty, file);
}

static void gflux_cons_tty_close(struct tty_struct *tty, struct file *file)
{
	struct gflux_cons_tty_session *sess = tty->driver_data;

	if (!sess)
		return;

	tty_port_close(&sess->port, tty, file);
}

static void gflux_cons_tty_hangup(struct tty_struct *tty)
{
	struct gflux_cons_tty_session *sess = tty->driver_data;

	if (!sess)
		return;

	tty_port_hangup(&sess->port);
}

static unsigned int gflux_cons_tty_write_room(struct tty_struct *tty)
{
	return GFLUX_CONSOLE_INPUT_BUF_SIZE;
}

static unsigned int gflux_cons_tty_chars_in_buffer(struct tty_struct *tty)
{
	return 0;
}

static ssize_t gflux_cons_tty_write(struct tty_struct *tty, const u8 *buf,
				   size_t count)
{
	struct gflux_cons_tty_session *sess = tty->driver_data;
	size_t off = 0;

	if (!sess || sess->stdout_fd < 0)
		return -EIO;

	while (off < count) {
		long ret = host_syscall(__NR_write, sess->stdout_fd, buf + off,
					count - off);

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
	struct gflux_cons_tty_session *sess = tty->driver_data;
	long ret;
	int err;

	err = tty_do_resize(tty, ws);
	if (err < 0)
		return err;

	if (!sess || sess->stdin_fd < 0)
		return 0;

	ret = host_syscall(__NR_ioctl, sess->stdin_fd, TIOCSWINSZ, ws);
	if (ret < 0)
		return (int)ret;

	return 0;
}

static const struct tty_operations gflux_cons_tty_ops = {
	.install = gflux_cons_tty_install,
	.cleanup = gflux_cons_tty_cleanup,
	.open = gflux_cons_tty_open,
	.close = gflux_cons_tty_close,
	.hangup = gflux_cons_tty_hangup,
	.write_room = gflux_cons_tty_write_room,
	.chars_in_buffer = gflux_cons_tty_chars_in_buffer,
	.write = gflux_cons_tty_write,
	.resize = gflux_cons_tty_resize,
};

static struct file *gflux_cons_tty_file_open(int flags)
{
	struct path root;
	struct inode *inode;
	struct file *file;
	dev_t dev;
	int ret;

	if (!gflux_cons_tty_driver)
		return ERR_PTR(-ENODEV);

	dev = MKDEV(gflux_cons_tty_driver->major,
		    gflux_cons_tty_driver->minor_start);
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

static int gflux_cons_install_tty_files(struct gflux_cons_tty_session *sess)
{
	static const int flags[3] = {
		O_RDONLY | O_CLOEXEC,
		O_WRONLY | O_CLOEXEC | O_NOCTTY,
		O_WRONLY | O_CLOEXEC | O_NOCTTY,
	};
	struct file *tty_files[3] = { NULL, NULL, NULL };
	bool opened = false;
	int ret;
	int fd;

	ret = ksys_setsid();
	if (ret < 0 && ret != -EPERM)
		return ret;

	for (fd = 0; fd < 3; fd++) {
		tty_files[fd] = gflux_cons_tty_file_open(flags[fd]);
		if (IS_ERR(tty_files[fd])) {
			ret = PTR_ERR(tty_files[fd]);
			tty_files[fd] = NULL;
			goto out;
		}
		opened = true;
	}

	return gflux_cons_install_files(tty_files);

out:
	for (fd = 0; fd < 3; fd++) {
		if (tty_files[fd])
			fput(tty_files[fd]);
	}
	if (!opened)
		gflux_cons_tty_session_stop_input(sess);
	return ret;
}

static long gflux_cons_file_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	struct gflux_cons_file_ctx *file_ctx = file->private_data;
	void __user *user = (void __user *)arg;
	union {
		int available;
		struct termios settings;
		struct winsize size;
	} value = {};
	bool input = false;
	size_t bytes;
	long ret;

	if (!file_ctx || file_ctx->host_fd < 0)
		return -EBADF;

	/* These legacy commands do not encode the layout in the command number.
	 * Only forward arguments with a known host-compatible wire type.
	 */
	switch (cmd) {
	case FIONREAD:
		bytes = sizeof(value.available);
		break;
	case TCSETS:
	case TCSETSW:
	case TCSETSF:
		input = true;
		fallthrough;
	case TCGETS:
		bytes = sizeof(value.settings);
		break;
	case TIOCSWINSZ:
		input = true;
		fallthrough;
	case TIOCGWINSZ:
		bytes = sizeof(value.size);
		break;
	default:
		return -ENOTTY;
	}
	if (input && copy_from_user(&value, user, bytes))
		return -EFAULT;
	ret = host_syscall(__NR_ioctl, file_ctx->host_fd, cmd, &value);
	if (ret < 0)
		return ret;
	if (!input && copy_to_user(user, &value, bytes))
		return -EFAULT;
	return ret;
}

static __poll_t gflux_cons_file_poll(struct file *file,
				    struct poll_table_struct *wait)
{
	struct gflux_cons_file_ctx *file_ctx = file->private_data;
	struct pollfd pfd = {};
	long ret;

	if (!file_ctx || file_ctx->host_fd < 0)
		return EPOLLERR;

	if (file_ctx->input) {
		struct gflux_cons_input_buf *input = file_ctx->input;
		__poll_t mask = 0;

		poll_wait(file, &input->read_waitq, wait);

		if (input->count > 0)
			mask |= EPOLLIN;
		if (input->eof)
			mask |= EPOLLHUP;
		return mask;
	}

	pfd.fd = (int)file_ctx->host_fd;
	pfd.events = POLLIN | POLLOUT | POLLPRI | POLLERR | POLLHUP;
	ret = host_syscall(__NR_poll, &pfd, 1, 0);
	if (ret < 0)
		return EPOLLERR;

	return (__poll_t)pfd.revents;
}

static int gflux_cons_file_release(struct inode *inode, struct file *file)
{
	struct gflux_cons_file_ctx *file_ctx = file->private_data;

	if (file_ctx) {
		if (file_ctx->input) {
			kthread_stop(file_ctx->input->thread);
			kfree(file_ctx->input);
			file_ctx->input = NULL;
		}
		if (file_ctx->close_on_release && file_ctx->host_fd >= 0)
			host_syscall(__NR_close, file_ctx->host_fd);
		kfree(file_ctx);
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


static struct file *gflux_cons_file_wrap(long host_fd, const char *file_name,
					int flags, bool close_on_release,
					bool pump_input)
{
	struct gflux_cons_file_ctx *file_ctx;
	struct file *file;

	if (host_fd < 0)
		return ERR_PTR(host_fd);

	file_ctx = kzalloc(sizeof(*file_ctx), GFP_KERNEL);
	if (!file_ctx)
		return ERR_PTR(-ENOMEM);

	file_ctx->host_fd = host_fd;
	file_ctx->close_on_release = close_on_release;
	if (pump_input) {
		file_ctx->input = gflux_cons_input_buf_create(host_fd);
		if (IS_ERR(file_ctx->input)) {
			long ret = PTR_ERR(file_ctx->input);

			if (close_on_release)
				host_syscall(__NR_close, host_fd);
			kfree(file_ctx);
			return ERR_PTR(ret);
		}
	}
	file = anon_inode_getfile(file_name, &gflux_cons_file_fops, file_ctx,
				  flags);
	if (IS_ERR(file)) {
		if (file_ctx->input) {
			kthread_stop(file_ctx->input->thread);
			kfree(file_ctx->input);
		}
		if (close_on_release)
			host_syscall(__NR_close, host_fd);
		kfree(file_ctx);
		return file;
	}

	return file;
}


static void gflux_cons_put_files(struct file *files[3])
{
	int fd;

	for (fd = 0; fd < 3; fd++) {
		if (files[fd])
			fput(files[fd]);
	}
}

static int gflux_cons_install_files(struct file *files[3])
{
	int ret = 0;
	int fd;

	for (fd = 0; fd < 3; fd++) {
		ret = replace_fd((unsigned int)fd, files[fd], 0);
		if (ret < 0) {
			pr_err("failed to install stdio fd %d: %d\n", fd, ret);
			break;
		}
	}

	gflux_cons_put_files(files);

	return ret;
}


int gflux_cons_install_boot_stdio(void)
{
	static const char *const file_names[3] = {
		"gflux-boot-stdin",
		"gflux-boot-stdout",
		"gflux-boot-stderr",
	};
	static int const oflags[3] = {
		O_RDONLY | O_CLOEXEC,
		O_WRONLY | O_CLOEXEC,
		O_WRONLY | O_CLOEXEC,
	};
	struct file *stdio[3] = { NULL, NULL, NULL };
	int ret;
	int fd;

	if (gflux_cons_tty_driver && gflux_cons_tty_host_fd_is_tty(0)) {
		gflux_cons_tty_session_prepare_boot();
		ret = gflux_cons_install_tty_files(&gflux_cons_tty0);
		if (ret >= 0)
			return 0;
	}

	for (fd = 0; fd < 3; fd++) {
		stdio[fd] = gflux_cons_file_wrap(gflux_cons_boot_fds[fd],
						 file_names[fd], oflags[fd], false,
						 fd == 0);
		if (!IS_ERR(stdio[fd]))
			continue;

		ret = PTR_ERR(stdio[fd]);
		stdio[fd] = NULL;
		gflux_cons_put_files(stdio);
		return ret;
	}

	return gflux_cons_install_files(stdio);
}

/*
 * Kernel console for printk output
 */
static void gflux_cons0_write(struct console *con, const char *str, unsigned len)
{
	/* Diagnostics use the host bridge; workload streams keep their own TTY. */
	gflux_ops_print(str, len);
}

static struct console gflux_cons0 = {
	.name = "gflux_cons",
	.write = gflux_cons0_write,
	.flags = CON_PRINTBUFFER,
	.index = -1,
};

static int __init gflux_printk_init(void)
{
	register_console(&gflux_cons0);
	return 0;
}
console_initcall(gflux_printk_init);

/*
 * TTY registration needs the character-device and TTY classes initialized.
 * The printk console is independent and already captures early diagnostics.
 */
int __init gflux_cons_init(void)
{
	int ret;

	gflux_cons_tty_driver =
		tty_alloc_driver(1,
				 TTY_DRIVER_DYNAMIC_DEV | TTY_DRIVER_REAL_RAW);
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

	ret = tty_register_driver(gflux_cons_tty_driver);
	if (ret < 0) {
		tty_driver_kref_put(gflux_cons_tty_driver);
		gflux_cons_tty_driver = NULL;
		return ret;
	}

	return 0;
}
device_initcall(gflux_cons_init);
