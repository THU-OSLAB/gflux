// SPDX-License-Identifier: GPL-2.0
/* The host process owns one restricted ring. The guest owns submission
 * and drains the CQ from its host-event vector, including during idle.
 */
#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/openat2.h>
#include <linux/poll.h>
#include <linux/semaphore.h>
#include <linux/uio.h>
#include <uapi/linux/io_uring.h>
#include <asm/event.h>
#include <asm/file_io.h>
#include <asm/host_call.h>
#include <gflux/linux/guest_image.h>

struct file_request {
	struct completion done;
	int result;
};

static struct {
	int fd;
	unsigned int depth;
	struct semaphore slots;
	void *rings;
	size_t ring_bytes;
	struct io_uring_sqe *sqes;
	struct io_uring_cqe *cqes;
	u32 *sq_head, *sq_tail;
	u32 *cq_head, *cq_tail;
	u32 cq_mask;
} io = { .fd = -1 };

static DEFINE_MUTEX(submit_lock);

static void file_completions(void *data)
{
	u32 head = READ_ONCE(*io.cq_head);
	u32 tail = smp_load_acquire(io.cq_tail);

	while (head != tail) {
		struct io_uring_cqe *cqe = &io.cqes[head & io.cq_mask];
		struct file_request *req = (void *)cqe->user_data;

		req->result = cqe->res;
		smp_store_release(io.cq_head, ++head);
		complete(&req->done);
	}
}

void __init gflux_file_io_init(const struct gflux_host_info *host)
{
	const struct io_uring_params *p = host->io_params;
	unsigned int i;
	u32 *array;
	int err;

	if (!p)
		return;
	io.depth = p->sq_entries;
	io.ring_bytes = max(p->sq_off.array + io.depth * sizeof(u32),
			    p->cq_off.cqes + p->cq_entries * sizeof(*io.cqes));
	io.rings = host_map_ring(host->io_fd, io.ring_bytes, IORING_OFF_SQ_RING);
	if (IS_ERR(io.rings)) {
		err = PTR_ERR(io.rings);
		goto unavailable;
	}
	io.sqes = host_map_ring(host->io_fd, io.depth * sizeof(*io.sqes), IORING_OFF_SQES);
	if (IS_ERR(io.sqes)) {
		err = PTR_ERR(io.sqes);
		goto unmap_ring;
	}
	io.sq_head = io.rings + p->sq_off.head;
	io.sq_tail = io.rings + p->sq_off.tail;
	io.cq_head = io.rings + p->cq_off.head;
	io.cq_tail = io.rings + p->cq_off.tail;
	io.cqes = io.rings + p->cq_off.cqes;
	io.cq_mask = p->cq_entries - 1;
	array = io.rings + p->sq_off.array;
	for (i = 0; i < io.depth; i++)
		array[i] = i;
	sema_init(&io.slots, io.depth);
	err = gflux_host_event_register(host->io_fd, POLLIN, file_completions, NULL);
	if (err < 0)
		goto unmap_sqes;
	io.fd = host->io_fd;
	return;

unmap_sqes:
	host_munmap((unsigned long)io.sqes, io.depth * sizeof(*io.sqes));
unmap_ring:
	host_munmap((unsigned long)io.rings, io.ring_bytes);
unavailable:
	pr_warn("gflux: synchronous file I/O (ring initialization: %d)\n", err);
}

/* All other CPUs have stopped and the host device has released its poll entries. */
void gflux_file_io_exit(void)
{
	if (io.fd < 0)
		return;
	host_munmap((unsigned long)io.sqes, io.depth * sizeof(*io.sqes));
	host_munmap((unsigned long)io.rings, io.ring_bytes);
}

static bool can_submit(void)
{
	return io.fd >= 0 && !in_atomic() && !irqs_disabled();
}

static long submit(struct io_uring_sqe *sqe)
{
	struct file_request req;
	u32 tail;
	long ret;

	/* Limit live requests, not just SQ entries. The CQ cannot overflow
	 * even if its interrupt is delayed while other CPUs keep submitting.
	 */
	init_completion(&req.done);
	down(&io.slots);
	mutex_lock(&submit_lock);
	tail = READ_ONCE(*io.sq_tail);
	sqe->user_data = (unsigned long)&req;
	io.sqes[tail & (io.depth - 1)] = *sqe;
	smp_store_release(io.sq_tail, tail + 1);
	ret = host_ring_enter(io.fd);
	/* No SQPOLL and no other submitter. Retract an unconsumed entry
	 * before returning, so the host can never see an expired stack.
	 */
	if (ret != 1 && smp_load_acquire(io.sq_head) == tail) {
		smp_store_release(io.sq_tail, tail);
		mutex_unlock(&submit_lock);
		ret = ret < 0 ? ret : -EIO;
	} else {
		mutex_unlock(&submit_lock);
		/* The SQE can point into the caller's stack or pinned pages.
		 * Do not unwind on a signal while the host still uses them.
		 */
		wait_for_completion(&req.done);
		ret = req.result;
	}
	up(&io.slots);
	return ret;
}

long gflux_io_openat(int dirfd, const char *name, int flags)
{
	struct open_how how = {
		.flags = flags | O_NONBLOCK,
		.resolve = RESOLVE_CACHED,
	};
	struct io_uring_sqe sqe = {
		.opcode = IORING_OP_OPENAT, .fd = dirfd, .addr = (unsigned long)name,
		.open_flags = flags,
	};
	long fd, ret;

	if (!can_submit() || (flags & (O_PATH | O_NONBLOCK | O_DIRECTORY)))
		return host_openat(dirfd, name, flags, 0);

	/* This path only reopens existing files. A cold lookup or a lease
	 * conflict needs a blocking open. Keep O_NONBLOCK private to the try.
	 */
	fd = host_openat2(dirfd, name, &how, sizeof(how));
	if (fd == -EAGAIN || fd == -EINVAL)
		return submit(&sqe);
	if (fd < 0)
		return fd;
	ret = host_fcntl(fd, F_SETFL, flags);
	if (ret < 0) {
		host_close(fd);
		return ret;
	}
	return fd;
}

long gflux_io_readv(int fd, const struct iovec *iov, int nr, loff_t pos)
{
	struct io_uring_sqe sqe = {
		.opcode = IORING_OP_READV, .fd = fd, .addr = (unsigned long)iov,
		.off = pos, .len = nr, .flags = IOSQE_ASYNC,
	};
	long ret;

	if (!can_submit())
		return host_preadv2(fd, iov, nr, pos, 0);
	ret = host_preadv2(fd, iov, nr, pos, RWF_NOWAIT);
	if (ret != -EAGAIN && ret != -EOPNOTSUPP)
		return ret;
	return submit(&sqe);
}

long gflux_io_writev(int fd, const struct iovec *iov, int nr, loff_t pos, int flags)
{
	struct io_uring_sqe sqe = {
		.opcode = IORING_OP_WRITEV, .fd = fd, .addr = (unsigned long)iov,
		.off = pos, .len = nr, .rw_flags = flags, .flags = IOSQE_ASYNC,
	};

	if (!can_submit())
		return host_pwritev2(fd, iov, nr, pos, flags);
	return submit(&sqe);
}

long gflux_io_fsync(int fd, bool datasync)
{
	struct io_uring_sqe sqe = {
		.opcode = IORING_OP_FSYNC, .fd = fd,
		.fsync_flags = datasync ? IORING_FSYNC_DATASYNC : 0,
	};

	if (!can_submit())
		return host_fsync(fd, datasync);
	return submit(&sqe);
}

long gflux_io_fallocate(int fd, int mode, loff_t pos, loff_t len)
{
	struct io_uring_sqe sqe = {
		.opcode = IORING_OP_FALLOCATE, .fd = fd, .off = pos,
		.addr = len, .len = mode,
	};

	if (!can_submit())
		return host_fallocate(fd, mode, pos, len);
	return submit(&sqe);
}
