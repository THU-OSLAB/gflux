/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_FILE_IO_H
#define _ASM_GFLUX_FILE_IO_H

#include <linux/types.h>

struct iovec;
struct gflux_host_info;

void gflux_file_io_init(const struct gflux_host_info *host);
void gflux_file_io_exit(void);

/* The caller keeps descriptors and buffers live until completion. */
long gflux_io_openat(int dirfd, const char *name, int flags);
long gflux_io_readv(int fd, const struct iovec *iov, int nr, loff_t pos);
long gflux_io_writev(int fd, const struct iovec *iov, int nr, loff_t pos, int flags);
long gflux_io_fsync(int fd, bool datasync);
long gflux_io_fallocate(int fd, int mode, loff_t pos, loff_t len);

#endif
