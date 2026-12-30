/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_LAYOUT_H
#define _GFLUX_LINUX_LAYOUT_H

#ifdef __ASSEMBLY__
#define GFLUX_ADDR(x) x
#else
#define GFLUX_ADDR(x) x##UL
#endif

#define GFLUX_PHYS_BASE GFLUX_ADDR(0x700000000000)
#define GFLUX_VMALLOC_START GFLUX_ADDR(0x100000000000)
#define GFLUX_VMALLOC_END GFLUX_ADDR(0x200000000000)
/* The guest image is loaded here, above the RAM window. */
#define GFLUX_IMAGE_BASE GFLUX_ADDR(0x740000000000)
#define GFLUX_IMAGE_END GFLUX_ADDR(0x780000000000)

#endif
