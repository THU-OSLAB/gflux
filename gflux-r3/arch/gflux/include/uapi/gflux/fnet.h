/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_FNET_H
#define _UAPI_GFLUX_FNET_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define GFLUX_FNET_CONFIG_VERSION 3U

/* Attach the interface's IPv4 TCP traffic to guest mlx5 directpath. */
struct gflux_fnet_config {
	__u32 version;
	__u32 ifindex;
	/* IPv4 values use host byte order, matching FastNet's net_addr. */
	__u32 address;
	__u32 netmask;
	__u32 gateway;
	__u32 reserved;
};

#define GFLUX_FNET_ATTACH _IOW('G', 0x40, struct gflux_fnet_config)

#endif /* _UAPI_GFLUX_FNET_H */
