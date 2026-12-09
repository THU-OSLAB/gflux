/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_DEV_H
#define _ASM_GFLUX_HOST_DEV_H

#include <asm/host_call.h>
#include <gflux/linux/abi.h>

extern int gflux_host_dev_fd;

/* Issue request @cmd to the gflux host device. */
static inline long gflux_host_dev_call_mm(unsigned int cmd, unsigned long arg)
{
	return host_ioctl(gflux_host_dev_fd, cmd, arg);
}

void gflux_host_dev_init(void);
void gflux_host_dev_exit(void);

#endif
