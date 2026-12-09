#ifndef _GFLUX_LINUX_MM_H
#define _GFLUX_LINUX_MM_H

#include <asm/host_call.h>
#include <gflux/linux/abi.h>

extern int gflux_host_dev_fd;

/* Issue request @cmd to the gflux host device. */
static inline long gflux_host_dev_call_mm(unsigned int cmd, unsigned long arg)
{
	return host_ioctl(gflux_host_dev_fd, cmd, arg);
}

#endif /* _GFLUX_LINUX_MM_H */
