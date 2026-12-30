// SPDX-License-Identifier: GPL-2.0
/*
 * gflux_hostfs regular files: opening host descriptors, read and write
 * passthrough, the page cache of memory-mapped files, fsync and fallocate.
 */
#include <asm/host_call.h>
#include <asm/file_io.h>
#include <linux/dcache.h>
#include <linux/falloc.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/task_io_accounting_ops.h>
#include <linux/uio.h>
#include <linux/writeback.h>
#include "hostfs.h"

/*
 * Open @dentry on the host. A file export's root is reopened via its proc
 * link, which must be followed: it names the exported object itself, and
 * O_NOFOLLOW on it fails with ELOOP. A name below the root is not followed.
 */
long gflux_hostfs_open_host(struct dentry *dentry, int flags)
{
	struct gflux_hostfs_at at;
	char proc[32];
	long fd;

	flags |= O_CLOEXEC;
	if (d_is_dir(dentry)) {
		long dirfd = gflux_hostfs_dir_get(dentry);

		if (dirfd < 0)
			return dirfd;
		fd = host_openat(dirfd, ".", flags | O_DIRECTORY, 0);
		gflux_hostfs_dir_put(dentry);
		return fd;
	}
	if (IS_ROOT(dentry)) {
		snprintf(proc, sizeof(proc), "/proc/self/fd/%d",
			 gflux_hostfs_sb(dentry->d_sb)->fd);
		return gflux_io_openat(AT_FDCWD, proc, flags);
	}
	fd = gflux_hostfs_at_get(dentry, &at);
	if (fd)
		return fd;
	fd = gflux_io_openat(at.dirfd, at.name, flags | O_NOFOLLOW);
	gflux_hostfs_at_put(&at);
	return fd;
}

/*
 * A mapping outlives the descriptor it was created from. Duplicate that
 * descriptor into the inode instead of reopening the name: the file may be
 * unlinked or renamed over between open and mmap, and a name lookup would
 * then fail or bind the page cache to a different host file.
 */
static int gflux_hostfs_cache_file_fd(struct file *file, fmode_t mode)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(file_inode(file));
	long fd = gflux_hostfs_file_fd(file);
	long dup;
	int ret = 0;

	mutex_lock(&hi->open_lock);
	if ((mode & FMODE_READ) && hi->read_fd < 0) {
		dup = host_fcntl(fd, F_DUPFD_CLOEXEC, 0);
		if (dup < 0) {
			ret = dup;
			goto out;
		}
		WRITE_ONCE(hi->read_fd, dup);
	}
	if ((mode & FMODE_WRITE) && hi->write_fd < 0) {
		dup = host_fcntl(fd, F_DUPFD_CLOEXEC, 0);
		if (dup < 0) {
			ret = dup;
			goto out;
		}
		WRITE_ONCE(hi->write_fd, dup);
	}
out:
	mutex_unlock(&hi->open_lock);
	return ret;
}

/*
 * Finish a guest open with host descriptor @fd (opened here unless
 * atomic_open created the file). On an export the host may change, an open
 * after the attribute lifetime revalidates attributes and drops changed
 * cached pages: close-to-open consistency.
 */
int gflux_hostfs_open(struct inode *inode, struct file *file)
{
	long fd = gflux_hostfs_file_fd(file);

	if (fd < 0) {
		fd = gflux_hostfs_open_host(file->f_path.dentry, file->f_flags &
					    ~(O_CREAT | O_EXCL | O_TRUNC |
					      O_NOCTTY | O_APPEND));
		if (fd < 0)
			return fd;
	}
	if (S_ISREG(inode->i_mode) && !gflux_hostfs_attr_valid(inode)) {
		struct statx stx;
		u64 seq = gflux_hostfs_attr_seq(inode);

		if (!gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx))
			gflux_hostfs_set_attr_seq(inode, &stx, seq);
	}
	if (S_ISDIR(inode->i_mode))
		gflux_hostfs_set_dir_fresh(file, fd);
	else
		gflux_hostfs_set_file_fd(file, fd);
	if (S_ISREG(inode->i_mode))
		file->f_mode |= FMODE_CAN_ODIRECT;
	return 0;
}

int gflux_hostfs_release(struct inode *inode, struct file *file)
{
	/*
	 * A writable shared mapping holds its file until the last unmap.
	 * Finish writeback before eviction can discard the guest page cache,
	 * including when only a host descriptor still names the inode.
	 */
	if (file->f_mode & FMODE_WRITE && S_ISREG(inode->i_mode))
		filemap_write_and_wait(file->f_mapping);
	host_close(gflux_hostfs_file_fd(file));
	return 0;
}

static int gflux_hostfs_read_folio(struct file *file, struct folio *folio)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(folio->mapping->host);
	void *buf = kmap_local_folio(folio, 0);
	size_t size = folio_size(folio), done = 0;
	loff_t pos = folio_pos(folio);
	long ret = 0;

	while (done < size) {
		struct iovec iov = { .iov_base = buf + done, .iov_len = size - done };

		ret = gflux_io_readv(hi->read_fd, &iov, 1, pos + done);
		if (ret <= 0)
			break;
		done += ret;
	}
	if (ret >= 0) {
		memset(buf + done, 0, size - done);
		ret = 0;
	}
	flush_dcache_folio(folio);
	kunmap_local(buf);
	folio_end_read(folio, ret == 0);
	return ret;
}

/*
 * A readahead request covers consecutive folios, so the batch is one host
 * preadv. A short return is retried with the rest of the iovecs, like
 * read_folio retries: a signal may shorten the read before the host file
 * ends. Only a zero-byte read means EOF, and the rest of the batch is then
 * zero-filled so those folios are still usable. A failed read leaves those
 * folios not uptodate, and the page cache reads them again through
 * read_folio.
 */
static void gflux_hostfs_readahead_batch(struct gflux_hostfs_inode *hi,
					 struct folio **folios,
					 struct iovec *iov, void **kmap,
					 unsigned int nr)
{
	loff_t pos = folio_pos(folios[0]);
	unsigned int i = 0, j;
	bool eof = false;

	while (i < nr) {
		long ret = gflux_io_readv(hi->read_fd, iov + i, nr - i, pos);

		if (ret < 0)
			break;
		if (!ret) {
			eof = true;
			break;
		}
		while (i < nr && ret >= (long)iov[i].iov_len) {
			ret -= (long)iov[i].iov_len;
			pos += iov[i].iov_len;
			i++;
		}
		if (i < nr) {
			iov[i].iov_base += ret;
			iov[i].iov_len -= ret;
			pos += ret;
		}
	}

	if (eof) {
		for (j = i; j < nr; j++)
			memset(iov[j].iov_base, 0, iov[j].iov_len);
	}
	for (j = nr; j-- > 0;) {
		flush_dcache_folio(folios[j]);
		kunmap_local(kmap[j]);
		folio_end_read(folios[j], j < i || eof);
	}
}

/*
 * One preadv fills a batch of up to GFLUX_HOSTFS_IO_PAGES folios, so a
 * sequential read costs one host call per readahead window instead of one per
 * folio.  Each folio contributes one iovec of its own size.
 */
static void gflux_hostfs_readahead(struct readahead_control *rac)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(rac->mapping->host);
	struct folio *folios[GFLUX_HOSTFS_IO_PAGES];
	struct iovec iov[GFLUX_HOSTFS_IO_PAGES];
	void *kmap[GFLUX_HOSTFS_IO_PAGES];
	unsigned int nr = 0;
	struct folio *folio;

	while ((folio = readahead_folio(rac))) {
		kmap[nr] = kmap_local_folio(folio, 0);
		folios[nr] = folio;
		iov[nr].iov_base = kmap[nr];
		iov[nr].iov_len = folio_size(folio);
		if (++nr == GFLUX_HOSTFS_IO_PAGES) {
			gflux_hostfs_readahead_batch(hi, folios, iov, kmap, nr);
			nr = 0;
		}
	}
	if (nr)
		gflux_hostfs_readahead_batch(hi, folios, iov, kmap, nr);
}

/*
 * Submit one contiguous run of folios already marked PG_writeback (and
 * unlocked) with a single host pwritev2, retrying short writes.  PG_writeback
 * pins every folio in @mapping until folio_end_writeback() completes, so
 * unwritten folios can be redirtied before clearing PG_writeback.
 */
static int gflux_hostfs_writepages_batch(struct address_space *mapping,
					 struct writeback_control *wbc,
					 struct folio **folios,
					 struct iovec *iov, unsigned int nr,
					 bool *written)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(mapping->host);
	void *kmap[GFLUX_HOSTFS_IO_PAGES];
	loff_t pos = folio_pos(folios[0]);
	unsigned int i = 0, j;
	int error = 0;

	for (j = 0; j < nr; j++) {
		kmap[j] = kmap_local_folio(folios[j], 0);
		iov[j].iov_base = kmap[j];
	}

	while (i < nr) {
		long ret = gflux_io_writev(hi->write_fd, iov + i, nr - i, pos, 0);

		if (ret <= 0) {
			error = ret ?: -EIO;
			mapping_set_error(mapping, error);
			break;
		}
		*written = true;
		while (i < nr && ret >= (long)iov[i].iov_len) {
			ret -= (long)iov[i].iov_len;
			pos += iov[i].iov_len;
			i++;
		}
		if (i < nr) {
			iov[i].iov_base += ret;
			iov[i].iov_len -= ret;
			pos += ret;
		}
	}

	for (j = nr; j-- > 0;) {
		kunmap_local(kmap[j]);
		if (j >= i)
			folio_redirty_for_writepage(wbc, folios[j]);
		folio_end_writeback(folios[j]);
	}
	return error;
}

static int gflux_hostfs_writepages(struct address_space *mapping,
				   struct writeback_control *wbc)
{
	struct inode *inode = mapping->host;
	struct folio *folios[GFLUX_HOSTFS_IO_PAGES];
	struct iovec iov[GFLUX_HOSTFS_IO_PAGES];
	struct folio *folio = NULL;
	loff_t batch_end = 0;
	unsigned int nr = 0;
	bool written = false;
	int error = 0;

	while ((folio = writeback_iter(mapping, wbc, folio, &error))) {
		loff_t pos = folio_pos(folio);
		loff_t size = i_size_read(inode);
		size_t len = size > pos ?
			     min_t(loff_t, folio_size(folio), size - pos) : 0;

		error = 0;
		if (!len) {
			folio_unlock(folio);
			continue;
		}
		if (nr && pos != batch_end) {
			error = gflux_hostfs_writepages_batch(mapping, wbc,
							      folios, iov, nr,
							      &written);
			nr = 0;
			if (error && wbc->sync_mode != WB_SYNC_ALL) {
				folio_redirty_for_writepage(wbc, folio);
				folio_unlock(folio);
				continue;
			}
		}
		folio_start_writeback(folio);
		folio_unlock(folio);
		folios[nr] = folio;
		iov[nr].iov_len = len;
		batch_end = pos + len;
		if (++nr == GFLUX_HOSTFS_IO_PAGES) {
			int ret = gflux_hostfs_writepages_batch(mapping, wbc,
								folios, iov, nr,
								&written);

			if (ret && !error)
				error = ret;
			nr = 0;
		}
	}
	if (nr) {
		int ret = gflux_hostfs_writepages_batch(mapping, wbc, folios,
							iov, nr, &written);

		if (ret && !error)
			error = ret;
	}
	if (written)
		gflux_hostfs_attr_invalidate(inode);
	return error;
}

/*
 * Transfer between @iter and host descriptor @fd at @pos without a guest
 * copy: the iterator's pages are extracted (pinned for application memory)
 * and their guest direct-map addresses, which are host process addresses,
 * form the host iovec. A write at @pos -1 appends at the host's end of file.
 * The host decides alignment for O_DIRECT, end of file and short transfers.
 */
static ssize_t gflux_hostfs_host_io(struct file *file, struct iov_iter *iter,
				    loff_t pos, bool write)
{
	struct inode *inode = file_inode(file);
	u64 memory_mount = gflux_hostfs_sb(inode->i_sb)->memory_mount;
	bool memory = memory_mount && gflux_hostfs_i(inode)->mnt_id == memory_mount;
	long fd = gflux_hostfs_file_fd(file);
	struct page *pages[GFLUX_HOSTFS_IO_PAGES];
	struct iovec iov[GFLUX_HOSTFS_IO_PAGES];
	bool pinned = iov_iter_extract_will_pin(iter);
	ssize_t done = 0, ret = 0;

	while (iov_iter_count(iter)) {
		struct page **list = pages;
		size_t offset, left;
		unsigned int i, n, nr = 0;
		ssize_t got;

		got = iov_iter_extract_pages(iter, &list, SIZE_MAX,
					     GFLUX_HOSTFS_IO_PAGES, 0, &offset);
		if (got <= 0) {
			ret = got;
			break;
		}
		n = DIV_ROUND_UP(offset + got, PAGE_SIZE);
		for (i = 0, left = got; i < n; i++) {
			void *base = page_address(pages[i]) + offset;
			size_t len = min_t(size_t, left, PAGE_SIZE - offset);

			/* Physically adjacent pages are adjacent in the direct map. */
			if (nr && iov[nr - 1].iov_base + iov[nr - 1].iov_len == base)
				iov[nr - 1].iov_len += len;
			else
				iov[nr++] = (struct iovec){ base, len };
			left -= len;
			offset = 0;
		}
		if (write) {
			int flags = pos == -1 ? RWF_APPEND : 0;

			ret = memory ? host_pwritev2(fd, iov, nr, pos, flags) :
				       gflux_io_writev(fd, iov, nr, pos, flags);
		} else {
			ret = memory ? host_preadv2(fd, iov, nr, pos, 0) :
				       gflux_io_readv(fd, iov, nr, pos);
		}
		if (pinned) {
			if (write)
				unpin_user_pages(pages, n);
			else
				unpin_user_pages_dirty_lock(pages, n, ret > 0);
		}
		if (ret < got)
			iov_iter_revert(iter, got - max_t(ssize_t, ret, 0));
		if (ret <= 0)
			break;
		done += ret;
		if (pos >= 0)
			pos += ret;
		if (ret < got)
			break;
	}
	return done ?: ret;
}

/* Dirty pages of a shared mapping reach the host before it is read. */
static ssize_t gflux_hostfs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	size_t count = iov_iter_count(to);
	ssize_t ret;

	if (!count)
		return 0;
	ret = filemap_write_and_wait_range(iocb->ki_filp->f_mapping, iocb->ki_pos,
					   iocb->ki_pos + count - 1);
	if (ret)
		return ret;
	ret = gflux_hostfs_host_io(iocb->ki_filp, to, iocb->ki_pos, false);
	if (ret > 0)
		iocb->ki_pos += ret;
	file_accessed(iocb->ki_filp);
	return ret;
}

/*
 * Write through the open's host descriptor, as direct I/O does: dirty mapped
 * pages are written back first and the written range of the page cache is
 * invalidated after.  On MUTABLE exports, IOCB_APPEND delegates to host
 * RWF_APPEND + lseek(SEEK_CUR) because an external host writer may extend the
 * file concurrently.  On EXCLUSIVE exports, inode_lock() serializes all
 * writers and generic_write_checks() sets ki_pos to i_size, so we write
 * directly at ki_pos without RWF_APPEND or a trailing lseek().
 */
static ssize_t gflux_hostfs_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	long fd = gflux_hostfs_file_fd(file);
	bool host_append = (iocb->ki_flags & IOCB_APPEND) &&
			   gflux_hostfs_sb(inode->i_sb)->cache ==
			   GFLUX_HOSTFS_CACHE_MUTABLE;
	loff_t end;
	ssize_t ret;

	inode_lock(inode);
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
	ret = file_remove_privs(file);
	if (ret)
		goto out;
	if (host_append) {
		/* Host EOF may differ from cached i_size; flush dirty mapped pages first. */
		ret = filemap_write_and_wait(inode->i_mapping);
	} else {
		/* Write back and drop cached pages of the range, as direct I/O does. */
		ret = kiocb_invalidate_pages(iocb, iov_iter_count(from));
		/* A page dirtied again under us only moves the write to the host. */
		if (ret == -EBUSY)
			ret = 0;
	}
	if (ret)
		goto out;
	ret = gflux_hostfs_host_io(file, from, host_append ? -1 : iocb->ki_pos, true);
	if (ret <= 0)
		goto out;
	task_io_account_write(ret);
	end = host_append ? host_lseek(fd, 0, SEEK_CUR) : iocb->ki_pos + ret;
	if (end < 0) {
		if (inode->i_mapping->nrpages)
			invalidate_inode_pages2(inode->i_mapping);
		gflux_hostfs_attr_invalidate(inode);
		ret = end;
		goto out;
	}
	if (end >= ret) {
		iocb->ki_pos = end - ret;
		kiocb_invalidate_post_direct_write(iocb, ret);
	} else if (inode->i_mapping->nrpages) {
		invalidate_inode_pages2(inode->i_mapping);
	}
	iocb->ki_pos = end;
	/* The host stamped mtime and ctime; update size and attr_seq atomically. */
	spin_lock(&inode->i_lock);
	if (end > i_size_read(inode))
		i_size_write(inode, end);
	WRITE_ONCE(hi->attr_seq, hi->attr_seq + 1);
	WRITE_ONCE(hi->attr_stale, true);
	spin_unlock(&inode->i_lock);
out:
	inode_unlock(inode);
	return ret > 0 ? generic_write_sync(iocb, ret) : ret;
}

/*
 * A mapping is served from guest page cache, filled and written back through
 * inode descriptors that outlive the application's descriptors.
 */
static int gflux_hostfs_mmap_prepare(struct vm_area_desc *desc)
{
	fmode_t mode = FMODE_READ;
	int ret;

	if (vma_desc_test(desc, VMA_SHARED_BIT) &&
	    vma_desc_test(desc, VMA_MAYWRITE_BIT))
		mode |= FMODE_WRITE;
	ret = gflux_hostfs_cache_file_fd(desc->file, mode);
	return ret ?: generic_file_mmap_prepare(desc);
}

const struct address_space_operations gflux_hostfs_aops = {
	.read_folio = gflux_hostfs_read_folio,
	.readahead = gflux_hostfs_readahead,
	.writepages = gflux_hostfs_writepages,
	.dirty_folio = filemap_dirty_folio,
};

int gflux_hostfs_fsync(struct file *file, loff_t start, loff_t end,
		       int datasync)
{
	if (S_ISREG(file_inode(file)->i_mode)) {
		int ret = file_write_and_wait_range(file, start, end);

		if (ret)
			return ret;
	}
	return gflux_io_fsync(gflux_hostfs_file_fd(file), datasync);
}

/*
 * Allocation keeps file contents, so it leaves the page cache alone. Modes
 * that change contents or shift offsets write back dirty pages first, then
 * drop the affected cached range while page faults are held off.
 */
static long gflux_hostfs_fallocate(struct file *file, int mode, loff_t offset,
				   loff_t len)
{
	struct inode *inode = file_inode(file);
	struct address_space *mapping = inode->i_mapping;
	long fd = gflux_hostfs_file_fd(file);
	bool reshape = mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE |
			       FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_INSERT_RANGE);
	loff_t end = mode & (FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_INSERT_RANGE) ?
			     LLONG_MAX : offset + len - 1;
	struct statx stx;
	long ret;

	inode_lock(inode);
	if (reshape) {
		filemap_invalidate_lock(mapping);
		ret = filemap_write_and_wait_range(mapping, offset, end);
		if (ret)
			goto out;
	}
	ret = gflux_io_fallocate(fd, mode, offset, len);
	if (ret)
		goto out;
	if (reshape)
		truncate_pagecache_range(inode, offset, end);
	ret = gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx);
	if (!ret)
		gflux_hostfs_set_attr(inode, &stx);
	else
		gflux_hostfs_attr_invalidate(inode);
out:
	if (reshape)
		filemap_invalidate_unlock(mapping);
	inode_unlock(inode);
	return ret;
}

const struct file_operations gflux_hostfs_file_fops = {
	.llseek = generic_file_llseek,
	.read_iter = gflux_hostfs_read_iter,
	.write_iter = gflux_hostfs_write_iter,
	.mmap_prepare = gflux_hostfs_mmap_prepare,
	.splice_read = copy_splice_read,
	.splice_write = iter_file_splice_write,
	.open = gflux_hostfs_open,
	.release = gflux_hostfs_release,
	.fsync = gflux_hostfs_fsync,
	.fallocate = gflux_hostfs_fallocate,
};
