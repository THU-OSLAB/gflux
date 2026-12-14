// SPDX-License-Identifier: GPL-2.0
/* Each attached host file descriptor gets its own blocking blk-mq disk named
 * by the attachment ID. The manager attaches a locked, preformatted block
 * image; the inherited fd belongs to the host process for the guest's entire
 * lifetime. The guest never formats or resizes the image.
 */
#include <asm/host_call.h>
#include <asm/file_io.h>
#include <linux/uio.h>
#include <linux/blk-mq.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/sprintf.h>
#include <linux/string.h>

#define GFLUX_BLK_MAX_ATTACH 8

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

static blk_status_t transfer(struct attachment *att, struct request *rq)
{
	struct req_iterator iter;
	struct bio_vec bv;
	loff_t pos = (loff_t)blk_rq_pos(rq) << SECTOR_SHIFT;
	bool write = req_op(rq) == REQ_OP_WRITE;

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
		void *page = kmap_local_page(bv.bv_page);
		unsigned int done = 0;

		while (done < bv.bv_len) {
			void *buf = page + bv.bv_offset + done;
			size_t len = bv.bv_len - done;
			struct iovec iov = { .iov_base = buf, .iov_len = len };
			long ret = write ? gflux_io_writev(att->fd, &iov, 1, pos, 0) :
					   gflux_io_readv(att->fd, &iov, 1, pos);

			if (ret == -EINTR)
				continue;
			if (ret <= 0) {
				kunmap_local(page);
				return ret ? errno_to_blk_status(ret) : BLK_STS_IOERR;
			}
			done += ret;
			pos += ret;
		}
		kunmap_local(page);
	}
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
