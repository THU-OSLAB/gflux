// SPDX-License-Identifier: GPL-2.0
/*
 * gflux_hostfs regular files: opening host descriptors, the page cache and
 * direct I/O, fsync and fallocate.
 */
#include <asm/host_call.h>
#include <linux/dcache.h>
#include <linux/falloc.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/limits.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/stat.h>
#include <linux/string.h>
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
		return host_openat(AT_FDCWD, proc, flags, 0);
	}
	fd = gflux_hostfs_at_get(dentry, &at);
	if (fd)
		return fd;
	fd = host_openat(at.dirfd, at.name, flags | O_NOFOLLOW, 0);
	gflux_hostfs_at_put(&at);
	return fd;
}

static int gflux_hostfs_cache_fd(struct dentry *dentry, fmode_t mode)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(d_inode(dentry));
	long ret = 0;

	mutex_lock(&hi->open_lock);
	if ((mode & FMODE_READ) && hi->read_fd < 0) {
		ret = gflux_hostfs_open_host(dentry, O_RDONLY);
		if (ret < 0)
			goto out;
		hi->read_fd = ret;
	}
	if ((mode & FMODE_WRITE) && hi->write_fd < 0) {
		ret = gflux_hostfs_open_host(dentry, O_WRONLY);
		if (ret < 0)
			goto out;
		hi->write_fd = ret;
	}
	ret = 0;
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
	struct dentry *dentry = file->f_path.dentry;
	long fd = gflux_hostfs_file_fd(file);
	int ret;

	if (fd < 0) {
		fd = gflux_hostfs_open_host(dentry, file->f_flags &
					    ~(O_CREAT | O_EXCL | O_TRUNC | O_NOCTTY));
		if (fd < 0)
			return fd;
	}
	if (S_ISREG(inode->i_mode)) {
		if (!gflux_hostfs_attr_valid(inode)) {
			struct statx stx;

			if (!gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx)) {
				gflux_hostfs_set_attr(inode, &stx);
			}
		}
		ret = gflux_hostfs_cache_fd(dentry, file->f_mode);
		if (ret) {
			host_close(fd);
			return ret;
		}
	}
	gflux_hostfs_set_file_fd(file, fd);
	if (file->f_mode & FMODE_READ)
		file->f_mode |= FMODE_CAN_READ;
	if (file->f_mode & FMODE_WRITE)
		file->f_mode |= FMODE_CAN_WRITE;
	if (file->f_flags & O_DIRECT)
		file->f_mode |= FMODE_CAN_ODIRECT;
	return 0;
}

int gflux_hostfs_release(struct inode *inode, struct file *file)
{
	host_close(gflux_hostfs_file_fd(file));
	return 0;
}

static bool gflux_hostfs_iter_direct_io_aligned(const struct iov_iter *iter,
					       size_t len, loff_t pos)
{
	return !(iov_iter_alignment(iter) & (GFLUX_HOSTFS_DIRECT_IO_ALIGN - 1)) &&
	       !(len & (GFLUX_HOSTFS_DIRECT_IO_ALIGN - 1)) &&
	       !(pos & (GFLUX_HOSTFS_DIRECT_IO_ALIGN - 1));
}

static int gflux_hostfs_read_folio(struct file *file, struct folio *folio)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(folio->mapping->host);
	void *buf = kmap_local_folio(folio, 0);
	size_t size = folio_size(folio), done = 0;
	loff_t pos = folio_pos(folio);
	long ret = 0;

	while (done < size) {
		ret = host_pread(hi->read_fd,
				   buf + done, size - done, pos + done);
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
 * The default readahead window is 32 pages, so one batch fills it with one
 * host call while keeping the iovec and kmap arrays small enough for the
 * kernel stack.
 */
#define GFLUX_HOSTFS_READAHEAD_FOLIOS 32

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
		long ret = host_preadv(hi->read_fd, iov + i, nr - i, pos);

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
 * One preadv fills a batch, so a sequential read costs one host call per
 * readahead window instead of one per folio. Each folio contributes one
 * iovec of its own size, which also covers folios larger than a page.
 */
static void gflux_hostfs_readahead(struct readahead_control *rac)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(rac->mapping->host);
	struct folio *folios[GFLUX_HOSTFS_READAHEAD_FOLIOS];
	struct iovec iov[GFLUX_HOSTFS_READAHEAD_FOLIOS];
	void *kmap[GFLUX_HOSTFS_READAHEAD_FOLIOS];
	unsigned int nr = 0;
	struct folio *folio;

	while ((folio = readahead_folio(rac))) {
		kmap[nr] = kmap_local_folio(folio, 0);
		folios[nr] = folio;
		iov[nr].iov_base = kmap[nr];
		iov[nr].iov_len = folio_size(folio);
		if (++nr == GFLUX_HOSTFS_READAHEAD_FOLIOS) {
			gflux_hostfs_readahead_batch(hi, folios, iov, kmap, nr);
			nr = 0;
		}
	}
	if (nr)
		gflux_hostfs_readahead_batch(hi, folios, iov, kmap, nr);
}

static int gflux_hostfs_writepages(struct address_space *mapping,
				  struct writeback_control *wbc)
{
	struct inode *inode = mapping->host;
	struct folio *folio = NULL;
	int error = 0;

	while ((folio = writeback_iter(mapping, wbc, folio, &error))) {
		loff_t pos = folio_pos(folio);
		loff_t size = i_size_read(inode);
		size_t len = size > pos ? min_t(loff_t, folio_size(folio), size - pos) : 0;
		size_t done = 0;
		void *buf = kmap_local_folio(folio, 0);
		long ret = 0;

		folio_start_writeback(folio);
		while (done < len) {
			ret = host_pwrite(gflux_hostfs_i(inode)->write_fd,
					   buf + done, len - done, pos + done);
			if (ret <= 0) {
				error = ret ?: -EIO;
				mapping_set_error(mapping, error);
				folio_redirty_for_writepage(wbc, folio);
				break;
			}
			done += ret;
		}
		kunmap_local(buf);
		folio_end_writeback(folio);
		folio_unlock(folio);
	}
	WRITE_ONCE(gflux_hostfs_i(inode)->attr_stale, true);
	return error;
}

static int gflux_hostfs_write_begin(const struct kiocb *iocb,
		struct address_space *mapping, loff_t pos, unsigned len,
		struct folio **foliop, void **fsdata)
{
	struct folio *folio;

	folio = __filemap_get_folio(mapping, pos >> PAGE_SHIFT,
				   FGP_WRITEBEGIN, mapping_gfp_mask(mapping));
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	*foliop = folio;
	return 0;
}

static int gflux_hostfs_write_end(const struct kiocb *iocb,
		struct address_space *mapping, loff_t pos, unsigned len,
		unsigned copied, struct folio *folio, void *fsdata)
{
	void *buf = kmap_local_folio(folio, 0);
	long ret = host_pwrite(gflux_hostfs_i(mapping->host)->write_fd,
		buf + offset_in_folio(folio, pos), copied, pos);

	kunmap_local(buf);
	if (ret == folio_size(folio))
		folio_mark_uptodate(folio);
	if (ret > 0 && pos + ret > i_size_read(mapping->host))
		i_size_write(mapping->host, pos + ret);
	WRITE_ONCE(gflux_hostfs_i(mapping->host)->attr_stale, true);
	folio_unlock(folio);
	folio_put(folio);
	return ret;
}

/* Generic file I/O owns cache flush/invalidation and offset accounting. */
static ssize_t gflux_hostfs_direct_IO(struct kiocb *iocb, struct iov_iter *iter)
{
	bool write = iov_iter_rw(iter) == WRITE;
	size_t len = iov_iter_count(iter), done = 0;
	loff_t pos = iocb->ki_pos;
	long fd = gflux_hostfs_file_fd(iocb->ki_filp), err = 0;
	char *buf;

	if (!gflux_hostfs_iter_direct_io_aligned(iter, len, pos))
		return -EINVAL;
	buf = (char *)__get_free_page(GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	while (done < len) {
		size_t chunk = min_t(size_t, len - done, PAGE_SIZE);
		size_t copied;
		long ret;

		if (write) {
			copied = copy_from_iter(buf, chunk, iter);
			if (copied != chunk) {
				iov_iter_revert(iter, copied);
				err = -EFAULT;
				break;
			}
		}
		ret = write ? host_pwrite(fd, buf, chunk, pos + done) :
			      host_pread(fd, buf, chunk, pos + done);
		if (write && ret < (long)chunk)
			iov_iter_revert(iter, chunk - max(ret, 0L));
		if (ret <= 0) {
			err = ret;
			break;
		}
		if (!write) {
			copied = copy_to_iter(buf, ret, iter);
			if (copied != ret) {
				done += copied;
				err = -EFAULT;
				break;
			}
		}
		done += ret;
		if (ret < chunk)
			break;
	}
	free_page((unsigned long)buf);
	return done ? done : err;
}

const struct address_space_operations gflux_hostfs_aops = {
	.read_folio = gflux_hostfs_read_folio,
	.readahead = gflux_hostfs_readahead,
	.writepages = gflux_hostfs_writepages,
	.dirty_folio = filemap_dirty_folio,
	.write_begin = gflux_hostfs_write_begin,
	.write_end = gflux_hostfs_write_end,
	.direct_IO = gflux_hostfs_direct_IO,
};

int gflux_hostfs_fsync(struct file *file, loff_t start, loff_t end,
			     int datasync)
{
	if (S_ISREG(file_inode(file)->i_mode)) {
		int ret = file_write_and_wait_range(file, start, end);

		if (ret)
			return ret;
	}
	return host_fsync(gflux_hostfs_file_fd(file), datasync);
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
	ret = host_fallocate(fd, mode, offset, len);
	if (ret)
		goto out;
	if (reshape)
		truncate_pagecache_range(inode, offset, end);
	ret = gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx);
	if (!ret) {
		gflux_hostfs_set_attr(inode, &stx);
	}
out:
	if (reshape)
		filemap_invalidate_unlock(mapping);
	inode_unlock(inode);
	return ret;
}

const struct file_operations gflux_hostfs_file_fops = {
	.llseek = generic_file_llseek,
	.read_iter = generic_file_read_iter,
	.write_iter = generic_file_write_iter,
	.mmap_prepare = generic_file_mmap_prepare,
	.splice_read = filemap_splice_read,
	.splice_write = iter_file_splice_write,
	.open = gflux_hostfs_open,
	.release = gflux_hostfs_release,
	.fsync = gflux_hostfs_fsync,
	.fallocate = gflux_hostfs_fallocate,
};
