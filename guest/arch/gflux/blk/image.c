// SPDX-License-Identifier: GPL-2.0
/*
 * Blocking blk-mq disk over an attached host file descriptor.
 *
 * The manager attaches a locked, preformatted block image via gflux.attach=
 * tokens; each inherited fd belongs to the host process for the guest's
 * lifetime. The guest never formats or resizes the image.
 */
#include <linux/blk-mq.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <asm/file_io.h>
#include <asm/host_call.h>

#define GFLUX_BLK_MAX_ATTACH	8
#define GFLUX_BLK_MAX_IOV	32

/* Immutable after late_initcall; queue_depth == 1 serializes request I/O. */
struct attachment {
	u32 id;
	int fd;
	struct blk_mq_tag_set tags;
};

static struct attachment attachments[GFLUX_BLK_MAX_ATTACH];
static unsigned int nr_attachments;

static int __init attach_setup(char *value)
{
	unsigned int id, i;
	int fd;

	if (sscanf(value, "%u:%d", &id, &fd) != 2 ||
	    value[0] < '0' || value[0] > '9' || id == 0 || fd < 0) {
		pr_warn("gflux: ignoring invalid gflux.attach=%s\n", value);
		return 1;
	}
	for (i = 0; i < nr_attachments; i++) {
		if (attachments[i].id == id) {
			pr_warn("gflux: ignoring duplicate attachment %u\n", id);
			return 1;
		}
	}
	if (nr_attachments == GFLUX_BLK_MAX_ATTACH) {
		pr_warn("gflux: ignoring attachment %u: table full\n", id);
		return 1;
	}
	attachments[nr_attachments].id = id;
	attachments[nr_attachments].fd = fd;
	nr_attachments++;
	return 1;
}
__setup("gflux.attach=", attach_setup);

/*
 * Submit @iov[0..@count-1] at *@pos, advancing through partial transfers and
 * retrying -EINTR until every byte completes or an error occurs.
 */
static blk_status_t submit_iov(int fd, struct iovec *iov, unsigned int count,
			       loff_t *pos, bool write)
{
	while (count) {
		long ret = write ? gflux_io_writev(fd, iov, count, *pos, 0) :
				   gflux_io_readv(fd, iov, count, *pos);

		if (ret == -EINTR)
			continue;
		if (ret <= 0)
			return ret ? errno_to_blk_status(ret) : BLK_STS_IOERR;

		*pos += ret;
		while (count && (size_t)ret >= iov->iov_len) {
			ret -= iov->iov_len;
			iov++;
			count--;
		}
		if (count && ret) {
			iov->iov_base += ret;
			iov->iov_len -= ret;
		}
	}
	return BLK_STS_OK;
}

/*
 * Runs in blocking kworker context (BLK_MQ_F_BLOCKING). Batches bio segments
 * into stack iovecs (coalescing adjacent direct-mapped ranges) to amortize
 * host preadv/pwritev transitions.
 */
static blk_status_t transfer(struct attachment *att, struct request *rq)
{
	struct iovec iov[GFLUX_BLK_MAX_IOV];
	struct req_iterator iter;
	struct bio_vec bv;
	loff_t pos = (loff_t)blk_rq_pos(rq) << SECTOR_SHIFT;
	bool write = req_op(rq) == REQ_OP_WRITE;
	unsigned int count = 0;
	blk_status_t status;

	if (req_op(rq) == REQ_OP_FLUSH) {
		long ret;

		do {
			ret = gflux_io_fsync(att->fd, true);
		} while (ret == -EINTR);
		return ret < 0 ? errno_to_blk_status(ret) : BLK_STS_OK;
	}
	if (!write && req_op(rq) != REQ_OP_READ)
		return BLK_STS_NOTSUPP;

	rq_for_each_segment(bv, rq, iter) {
		void *buf = page_address(bv.bv_page) + bv.bv_offset;

		if (count > 0 &&
		    iov[count - 1].iov_base + iov[count - 1].iov_len == buf) {
			iov[count - 1].iov_len += bv.bv_len;
			continue;
		}
		if (count == GFLUX_BLK_MAX_IOV) {
			status = submit_iov(att->fd, iov, count, &pos, write);
			if (status != BLK_STS_OK)
				return status;
			count = 0;
		}
		iov[count].iov_base = buf;
		iov[count].iov_len = bv.bv_len;
		count++;
	}
	if (count)
		return submit_iov(att->fd, iov, count, &pos, write);
	return BLK_STS_OK;
}

static blk_status_t image_queue_rq(struct blk_mq_hw_ctx *hctx,
				   const struct blk_mq_queue_data *bd)
{
	struct attachment *att = bd->rq->q->disk->private_data;

	blk_mq_start_request(bd->rq);
	blk_mq_end_request(bd->rq, transfer(att, bd->rq));
	return BLK_STS_OK;
}

static const struct blk_mq_ops mq_ops = {
	.queue_rq = image_queue_rq,
};
static const struct block_device_operations disk_ops = {
	.owner = THIS_MODULE,
};

static void __init attach_disk(struct attachment *att)
{
	struct queue_limits limits = {
		.logical_block_size = SECTOR_SIZE,
		.physical_block_size = PAGE_SIZE,
		.features = BLK_FEAT_WRITE_CACHE,
	};
	char name[DISK_NAME_LEN];
	struct gendisk *disk;
	long size;
	int len, err;

	len = snprintf(name, sizeof(name), "gfluxblk%u", att->id);
	if (len < 0 || len >= DISK_NAME_LEN) {
		pr_warn("gflux: attachment %u does not fit a disk name\n", att->id);
		return;
	}
	size = host_lseek(att->fd, 0, SEEK_END);
	if (size <= 0 || (size & (SECTOR_SIZE - 1))) {
		pr_warn("gflux: attachment %u: invalid size %ld\n",
			att->id, size);
		return;
	}
	att->tags.ops = &mq_ops;
	att->tags.nr_hw_queues = 1;
	att->tags.queue_depth = 1;
	att->tags.numa_node = NUMA_NO_NODE;
	att->tags.flags = BLK_MQ_F_BLOCKING | BLK_MQ_F_NO_SCHED_BY_DEFAULT;
	err = blk_mq_alloc_tag_set(&att->tags);
	if (err) {
		pr_warn("gflux: attachment %u: tag set allocation failed: %d\n",
			att->id, err);
		return;
	}
	disk = blk_mq_alloc_disk(&att->tags, &limits, NULL);
	if (IS_ERR(disk)) {
		pr_warn("gflux: attachment %u: disk allocation failed: %ld\n",
			att->id, PTR_ERR(disk));
		goto free_tags;
	}
	disk->private_data = att;
	disk->fops = &disk_ops;
	disk->flags |= GENHD_FL_NO_PART;
	strscpy(disk->disk_name, name, DISK_NAME_LEN);
	set_capacity(disk, size >> SECTOR_SHIFT);
	err = add_disk(disk);
	if (err) {
		pr_warn("gflux: attachment %u: add_disk failed: %d\n",
			att->id, err);
		put_disk(disk);
		goto free_tags;
	}
	return;
free_tags:
	blk_mq_free_tag_set(&att->tags);
}

static int __init image_init(void)
{
	unsigned int i;

	for (i = 0; i < nr_attachments; i++)
		attach_disk(&attachments[i]);
	return 0;
}
late_initcall_sync(image_init);
