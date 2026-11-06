/* SPDX-License-Identifier: GPL-2.0 */
static int flux_hostfs_read_folio(struct file *file, struct folio *folio)
{
	struct flux_hostfs_inode *hi = flux_hostfs_i(folio->mapping->host);
	void *buf = kmap_local_folio(folio, 0);
	size_t size = folio_size(folio), done = 0;
	loff_t pos = folio_pos(folio);
	long ret = 0;

	while (done < size) {
		ret = host_syscall(__NR_pread64, hi->read_fd,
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

static int flux_hostfs_writepages(struct address_space *mapping,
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
			ret = host_syscall(__NR_pwrite64, flux_hostfs_i(inode)->write_fd,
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
	return error;
}

static int flux_hostfs_write_begin(const struct kiocb *iocb,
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

static int flux_hostfs_write_end(const struct kiocb *iocb,
		struct address_space *mapping, loff_t pos, unsigned len,
		unsigned copied, struct folio *folio, void *fsdata)
{
	void *buf = kmap_local_folio(folio, 0);
	long ret = host_syscall(__NR_pwrite64,
		flux_hostfs_i(mapping->host)->write_fd,
		buf + offset_in_folio(folio, pos), copied, pos);

	kunmap_local(buf);
	if (ret == folio_size(folio))
		folio_mark_uptodate(folio);
	if (ret > 0 && pos + ret > i_size_read(mapping->host))
		i_size_write(mapping->host, pos + ret);
	folio_unlock(folio);
	folio_put(folio);
	return ret;
}

#define GFLUX_HOSTFS_WRITEBACK .writepages = flux_hostfs_writepages,
