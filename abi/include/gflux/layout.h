/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_LAYOUT_H
#define _GFLUX_LINUX_LAYOUT_H
#define GFLUX_PHYS_BASE 0x700000000000UL
#define GFLUX_VMALLOC_START 0x100000000000UL
#define GFLUX_VMALLOC_END 0x200000000000UL
/* The guest image is loaded here, above the RAM window. */
#define GFLUX_IMAGE_BASE 0x740000000000UL
#define GFLUX_IMAGE_END 0x780000000000UL

#endif
