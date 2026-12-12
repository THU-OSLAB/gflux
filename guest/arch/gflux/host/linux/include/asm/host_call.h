/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_CALL_H
#define _ASM_GFLUX_HOST_CALL_H

/*
 * The guest kernel runs inside the host process, so a host call is a Linux
 * system call of that process. This header is the only place the guest names
 * host system call numbers: every other file uses these typed calls.
 *
 * Pointers name host process memory, which includes guest kernel and direct
 * map addresses but never an application address. Results are host return
 * values: a negative errno on failure.
 */

#include <linux/linkage.h>
#include <linux/types.h>
#include <asm/unistd.h>

struct iovec;
struct open_how;
struct sockaddr;
struct pollfd;
struct statx;
struct statfs;
struct timespec64;

asmlinkage long host_syscall(long nr, ...);

static inline __noreturn void host_exit_group(int status)
{
	host_syscall(__NR_exit_group, status);
	unreachable();
}

/* Descriptor I/O. */
static inline long host_close(int fd)
{
	return host_syscall(__NR_close, fd);
}

static inline long host_read(int fd, void *buf, size_t len)
{
	return host_syscall(__NR_read, fd, buf, len);
}

static inline long host_write(int fd, const void *buf, size_t len)
{
	return host_syscall(__NR_write, fd, buf, len);
}

static inline long host_pread(int fd, void *buf, size_t len, loff_t pos)
{
	return host_syscall(__NR_pread64, fd, buf, len, pos);
}

static inline long host_pwrite(int fd, const void *buf, size_t len, loff_t pos)
{
	return host_syscall(__NR_pwrite64, fd, buf, len, pos);
}

static inline long host_preadv(int fd, const struct iovec *iov, int nr,
			       loff_t pos)
{
	return host_syscall(__NR_preadv, fd, iov, nr, pos, 0);
}

/* @pos -1 writes at the descriptor's file position. */
static inline long host_pwritev2(int fd, const struct iovec *iov, int nr,
				 loff_t pos, int flags)
{
	return host_syscall(__NR_pwritev2, fd, iov, nr, pos, 0, flags);
}

static inline long host_lseek(int fd, loff_t offset, int whence)
{
	return host_syscall(__NR_lseek, fd, offset, whence);
}

static inline long host_fsync(int fd, bool datasync)
{
	return host_syscall(datasync ? __NR_fdatasync : __NR_fsync, fd);
}

static inline long host_ftruncate(int fd, loff_t size)
{
	return host_syscall(__NR_ftruncate, fd, size);
}

static inline long host_fallocate(int fd, int mode, loff_t offset, loff_t len)
{
	return host_syscall(__NR_fallocate, fd, mode, offset, len);
}

static inline long host_ioctl(int fd, unsigned int cmd, unsigned long arg)
{
	return host_syscall(__NR_ioctl, fd, cmd, arg);
}

static inline long host_fcntl(int fd, int cmd, unsigned long arg)
{
	return host_syscall(__NR_fcntl, fd, cmd, arg);
}

static inline long host_poll(struct pollfd *fds, unsigned int nr, int timeout)
{
	return host_syscall(__NR_poll, fds, nr, timeout);
}

static inline long host_getdents64(int fd, void *buf, size_t len)
{
	return host_syscall(__NR_getdents64, fd, buf, len);
}

static inline long host_fstatfs(int fd, struct statfs *buf)
{
	return host_syscall(__NR_fstatfs, fd, buf);
}

static inline long host_fchown(int fd, uid_t uid, gid_t gid)
{
	return host_syscall(__NR_fchown, fd, uid, gid);
}

/* Extended attributes. */
static inline long host_fgetxattr(int fd, const char *name, void *value,
				  size_t size)
{
	return host_syscall(__NR_fgetxattr, fd, name, value, size);
}

static inline long host_flistxattr(int fd, char *list, size_t size)
{
	return host_syscall(__NR_flistxattr, fd, list, size);
}

static inline long host_fsetxattr(int fd, const char *name,
				  const void *value, size_t size, int flags)
{
	return host_syscall(__NR_fsetxattr, fd, name, value, size, flags);
}

static inline long host_fremovexattr(int fd, const char *name)
{
	return host_syscall(__NR_fremovexattr, fd, name);
}

/* Names relative to a directory descriptor. */
static inline long host_openat(int dirfd, const char *name, int flags,
			       umode_t mode)
{
	return host_syscall(__NR_openat, dirfd, name, flags, mode);
}

static inline long host_openat2(int dirfd, const char *name,
				const struct open_how *how, size_t size)
{
	return host_syscall(__NR_openat2, dirfd, name, how, size);
}

static inline long host_statx(int dirfd, const char *name, int flags,
			      unsigned int mask, struct statx *stx)
{
	return host_syscall(__NR_statx, dirfd, name, flags, mask, stx);
}

static inline long host_mkdirat(int dirfd, const char *name, umode_t mode)
{
	return host_syscall(__NR_mkdirat, dirfd, name, mode);
}

static inline long host_mknodat(int dirfd, const char *name, umode_t mode,
				unsigned int dev)
{
	return host_syscall(__NR_mknodat, dirfd, name, mode, dev);
}

static inline long host_symlinkat(const char *target, int dirfd,
				  const char *name)
{
	return host_syscall(__NR_symlinkat, target, dirfd, name);
}

static inline long host_linkat(int old_dirfd, const char *old_name,
			       int new_dirfd, const char *new_name, int flags)
{
	return host_syscall(__NR_linkat, old_dirfd, old_name, new_dirfd,
			    new_name, flags);
}

static inline long host_unlinkat(int dirfd, const char *name, int flags)
{
	return host_syscall(__NR_unlinkat, dirfd, name, flags);
}

static inline long host_renameat2(int old_dirfd, const char *old_name,
				  int new_dirfd, const char *new_name,
				  unsigned int flags)
{
	return host_syscall(__NR_renameat2, old_dirfd, old_name, new_dirfd,
			    new_name, flags);
}

static inline long host_readlinkat(int dirfd, const char *name, char *buf,
				   size_t len)
{
	return host_syscall(__NR_readlinkat, dirfd, name, buf, len);
}

static inline long host_fchmodat2(int dirfd, const char *name, umode_t mode,
				  int flags)
{
	return host_syscall(__NR_fchmodat2, dirfd, name, mode, flags);
}

static inline long host_fchownat(int dirfd, const char *name, uid_t uid,
				 gid_t gid, int flags)
{
	return host_syscall(__NR_fchownat, dirfd, name, uid, gid, flags);
}

static inline long host_utimensat(int dirfd, const char *name,
				  const struct timespec64 *times, int flags)
{
	return host_syscall(__NR_utimensat, dirfd, name, times, flags);
}

/* Sockets. */
static inline long host_accept4(int fd, int flags)
{
	return host_syscall(__NR_accept4, fd, NULL, NULL, flags);
}

static inline long host_send(int fd, const void *buf, size_t len, int flags)
{
	return host_syscall(__NR_sendto, fd, buf, len, flags, NULL, 0);
}


/* Sockets. */
static inline long host_socket(int domain, int type, int protocol)
{
	return host_syscall(__NR_socket, domain, type, protocol);
}

static inline long host_bind(int fd, const struct sockaddr *addr, int len)
{
	return host_syscall(__NR_bind, fd, addr, len);
}

static inline long host_setsockopt(int fd, int level, int optname,
				   const void *optval, int optlen)
{
	return host_syscall(__NR_setsockopt, fd, level, optname, optval, optlen);
}

static inline long host_sendto(int fd, const void *buf, size_t len, int flags,
			       const struct sockaddr *addr, int addrlen)
{
	return host_syscall(__NR_sendto, fd, buf, len, flags, addr, addrlen);
}

static inline long host_recvfrom(int fd, void *buf, size_t len, int flags,
				 struct sockaddr *addr, int *addrlen)
{
	return host_syscall(__NR_recvfrom, fd, buf, len, flags, addr, addrlen);
}

/* Host mm. */
static inline long host_mmap(unsigned long addr, unsigned long len, int prot,
			     int flags, int fd, loff_t offset)
{
	return host_syscall(__NR_mmap, addr, len, prot, flags, fd, offset);
}

static inline long host_munmap(unsigned long addr, unsigned long len)
{
	return host_syscall(__NR_munmap, addr, len);
}

static inline long host_mprotect(unsigned long addr, unsigned long len, int prot)
{
	return host_syscall(__NR_mprotect, addr, len, prot);
}

static inline long host_madvise(unsigned long addr, unsigned long len, int advice)
{
	return host_syscall(__NR_madvise, addr, len, advice);
}

/* Process, CPU and time. */
static inline long host_getpid(void)
{
	return host_syscall(__NR_getpid);
}

static inline long host_gettid(void)
{
	return host_syscall(__NR_gettid);
}

static inline long host_geteuid(void)
{
	return host_syscall(__NR_geteuid);
}

static inline long host_getegid(void)
{
	return host_syscall(__NR_getegid);
}

static inline long host_prctl(int option, unsigned long arg)
{
	return host_syscall(__NR_prctl, option, arg, 0, 0, 0);
}

static inline long host_iopl(unsigned int level)
{
	return host_syscall(__NR_iopl, level);
}

static inline long host_ioperm(unsigned long from, unsigned long nr, int on)
{
	return host_syscall(__NR_ioperm, from, nr, on);
}

static inline long host_clock_gettime(clockid_t clock, struct timespec64 *ts)
{
	return host_syscall(__NR_clock_gettime, clock, ts);
}

#endif /* _ASM_GFLUX_HOST_CALL_H */
