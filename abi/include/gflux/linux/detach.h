/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_DETACH_H
#define _GFLUX_LINUX_DETACH_H

/* One gate restricted to CPL2, with native x86-64 syscall arguments. */
#define GFLUX_DETACH_GATE 0x80
/* GUEST takes the exclusive end of the loaded ELF, including BSS. */
#define GFLUX_DETACH_GUEST 0x4707
#define GFLUX_DETACH_RUN 0x4708
#define GFLUX_DETACH_LEAVE 0x4709
#define GFLUX_DETACH_VUNMAP 0x470a

#ifndef __ASSEMBLY__
#include <linux/ioctl.h>
#include <linux/types.h>

/* REGISTER_RAM and ASPACE_CREATE/DESTROY/BIND use the shared device ABI.
 * A zero binding restores the calling thread's control mm.
 */
#define GFLUX_DETACH_PATH "/dev/gflux_detach"

/* Each mapping projects an explicitly selected range of the instance
 * RAM object. UNMAP requires zero for both prot and offset.
 */
struct gflux_detach_mapping {
	__u32 key;
	__u32 prot;
	__u64 address;
	__u64 offset;
	__u64 length;
};
#define GFLUX_DETACH_ASPACE_MAP _IOW('G', 5, struct gflux_detach_mapping)
#define GFLUX_DETACH_ASPACE_UNMAP _IOW('G', 6, struct gflux_detach_mapping)
_Static_assert(sizeof(struct gflux_detach_mapping) == 32, "detach mapping layout");
#endif
#endif
