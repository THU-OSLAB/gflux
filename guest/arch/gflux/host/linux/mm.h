#ifndef _GFLUX_LINUX_MM_H
#define _GFLUX_LINUX_MM_H

#include "syscall.h"
#include <gflux/linux/abi.h>
#include <asm/unistd.h>

extern int gflux_host_dev_fd;


#define gflux_host_dev_call_mm(cmd, arg) \
	host_syscall(__NR_ioctl, (unsigned long)gflux_host_dev_fd, \
		     (unsigned long)(cmd), (unsigned long)(arg))

#endif /* _GFLUX_LINUX_MM_H */
