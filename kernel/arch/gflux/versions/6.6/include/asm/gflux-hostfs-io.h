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
	if (ret < 0) {
		folio_set_error(folio);
	} else {
		memset(buf + done, 0, size - done);
		folio_mark_uptodate(folio);
		ret = 0;
	}
	flush_dcache_folio(folio);
	kunmap_local(buf);
	folio_unlock(folio);
	return ret;
}

static int flux_hostfs_writepage(struct page *page,
				 struct writeback_control *wbc)
{
	struct address_space *mapping = page->mapping;
	struct inode *inode = mapping->host;
	loff_t pos = page_offset(page), size = i_size_read(inode);
	size_t len = size > pos ? min_t(loff_t, PAGE_SIZE, size - pos) : 0;
	size_t done = 0;
	void *buf = kmap_local_page(page);
	long ret = 0;

	set_page_writeback(page);
	while (done < len) {
		ret = host_syscall(__NR_pwrite64, flux_hostfs_i(inode)->write_fd,
				   buf + done, len - done, pos + done);
		if (ret <= 0) {
			ret = ret ?: -EIO;
			mapping_set_error(mapping, ret);
			redirty_page_for_writepage(wbc, page);
			break;
		}
		done += ret;
	}
	kunmap_local(buf);
	end_page_writeback(page);
	unlock_page(page);
	return ret < 0 ? ret : 0;
}

/* As in Linux hostfs: partial writes reach the backing file before unlock.
 * An incomplete, previously uncached page stays !uptodate and is read back
 * through read_folio; an existing mapped page is updated under its page lock.
 */
static int flux_hostfs_write_begin(struct file *file,
				  struct address_space *mapping, loff_t pos,
				  unsigned len, struct page **pagep,
				  void **fsdata)
{
	*pagep = grab_cache_page_write_begin(mapping, pos >> PAGE_SHIFT);
	return *pagep ? 0 : -ENOMEM;
}

static int flux_hostfs_write_end(struct file *file,
				struct address_space *mapping, loff_t pos,
				unsigned len, unsigned copied,
				struct page *page, void *fsdata)
{
	void *buf = kmap_local_page(page);
	long ret = host_syscall(__NR_pwrite64,
			       flux_hostfs_i(mapping->host)->write_fd,
			       buf + offset_in_page(pos), copied, pos);

	kunmap_local(buf);
	if (ret == PAGE_SIZE)
		SetPageUptodate(page);
	if (ret > 0 && pos + ret > i_size_read(mapping->host))
		i_size_write(mapping->host, pos + ret);
	unlock_page(page);
	put_page(page);
	return ret;
}


#define GFLUX_HOSTFS_WRITEBACK .writepage = flux_hostfs_writepage,
