#ifndef _GFLUX_SYSCALL_H
#define _GFLUX_SYSCALL_H

#include <gflux/base.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Convenience wrappers around the generated gFlux syscall entry points.
 *
 * They do not change syscall semantics; they only encode common call patterns
 * used throughout the userspace runtime.
 */
static inline long gflux_sys_stat(const char *path, struct gflux_stat *buf)
{
	return gflux_sys_newfstatat(GFLUX_AT_FDCWD, path, buf, 0);
}

static inline long gflux_sys_lstat(const char *path, struct gflux_stat *buf)
{
	return gflux_sys_newfstatat(GFLUX_AT_FDCWD, path, buf,
				   GFLUX_AT_SYMLINK_NOFOLLOW);
}

static inline long gflux_sys_fstat(int fd, struct gflux_stat *buf)
{
	return gflux_sys_newfstatat(fd, "", buf, GFLUX_AT_EMPTY_PATH);
}

#ifdef CONFIG_GFLUX_FNET
static inline long gflux_sys_send(int fd, void *buf, size_t len, int flags)
{
	return gflux_sys_sendto(fd, buf, len, flags, 0, 0);
}
#endif

#ifdef CONFIG_GFLUX_FNET
static inline long gflux_sys_recv(int fd, void *buf, size_t len, int flags)
{
	return gflux_sys_recvfrom(fd, buf, len, flags, 0, 0);
}
#endif

/*
 * Halt the gFlux kernel and return control to the host runtime.
 */
static inline long gflux_sys_halt(void)
{
	return gflux_sys_reboot(GFLUX_LINUX_REBOOT_MAGIC1,
			       GFLUX_LINUX_REBOOT_MAGIC2,
			       GFLUX_LINUX_REBOOT_CMD_POWER_OFF, NULL);
}

#ifdef __cplusplus
}
#endif

#endif
