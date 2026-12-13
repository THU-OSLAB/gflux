/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ENTRY_FRAME_H
#define _GFLUX_ENTRY_FRAME_H

/* Shared layout of a pinned CPL2 state page. The ABI frame occupies
 * the beginning. Keep software scratch below the hardware entry stacks.
 */
#define ENTRY_SAVE_SP	1280
#define ENTRY_RSP0	2048
#define ENTRY_IST_SIZE	512

/* Offsets into struct gflux_thread_state. */
#define ST_FRAME_TOP	160
#define ST_R11		48
#define ST_CX		80
#define ST_IP		136
#define ST_FLAGS	144
#define ST_SP		152
#define ST_GSBASE	160
#define ST_EXIT		168
#define ST_VECTOR	176
#define ST_ERROR	184
#define ST_ADDRESS	192
#define ST_PENDING	200
#define ST_KERNEL_ENTRY	216
#define ST_KERNEL_SP	224
#define ST_KERNEL_GSBASE 232
#define ST_PUBLISH_COUNT 252
#define ST_SWITCH_ROOT	260
/* The guest-owned in_app flag in struct gflux_thread_state. */
#define ST_IN_APP	1032

/* Values of enum gflux_exit used by the switcher entries. */
#define SW_EXIT_SYSCALL		1
#define SW_EXIT_EXCEPTION	2
#define SW_EXIT_EVENT		3

/* Stride of the application IDT stubs; each entry.S pads to it. */
#define SW_STUB_SIZE	128
#define SW_IRQ_LANDING	96
#define SW_IRQ_TRAMP	104

#endif
