/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_SYSCALL_H
#define _UAPI_ASM_GFLUX_SYSCALL_H

#ifdef __ASSEMBLY__
#define GFLUX_HOST_OP(rust, name, number) .set GFLUX_HOST_SYSCALL_##name, number;
#else
enum gflux_abi_syscall_op {
#define GFLUX_HOST_OP(rust, name, number) GFLUX_HOST_SYSCALL_##name = number,
#endif
#include "syscall_defs.h"
#undef GFLUX_HOST_OP
#ifndef __ASSEMBLY__
};

#include <linux/types.h>

#define GFLUX_CONSOLE_WRITE_RAW 0
#define GFLUX_CONSOLE_WRITE_TEXT 1
#define GFLUX_MMIO_DIRECT 1
#define GFLUX_MMIO_MSIX 2

/* IMAGE_PRIVATE: a kernel image VA acquires stable private backing before
 * physical address export. A Seed GPA resolves only while mapped in this
 * instance; zero returns the number of image pages materialized so far.
 */

/* IRQ_BIND(bdf, table_entry, message_pointer, guest_cpu) creates or updates
 * the instance-owned route. It returns its stable slot and hardware message.
 */
struct gflux_irq_message {
	__u32 address_lo, address_hi, data;
};
_Static_assert(sizeof(struct gflux_irq_message) == 12, "IRQ message ABI");
#endif

#endif
