/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ENTRY_FRAME_H
#define _GFLUX_ENTRY_FRAME_H

/* Offsets into struct gflux_thread_state. */
#define ST_FRAME_TOP	152
#define ST_R11		48
#define ST_CX		80
#define ST_IP		128
#define ST_FLAGS	136
#define ST_SP		144
#define ST_GSBASE	152
#define ST_EXIT		160
#define ST_VECTOR	168
#define ST_ERROR	176
#define ST_ADDRESS	184
#define ST_PENDING	192
#define ST_KERNEL_ENTRY	208
#define ST_KERNEL_SP	216
#define ST_KERNEL_GSBASE 224
#define ST_ROOT_ID	232
#define ST_PUBLISH_COUNT 252

/* Values of enum gflux_exit used by the switcher entries. */
#define SW_EXIT_SYSCALL		1
#define SW_EXIT_EXCEPTION	2
#define SW_EXIT_EVENT		3

/* Stride of the application IDT stubs (1 cache line per vector); switch.S enforces it. */
#define SW_STUB_SIZE	64
#define SW_IRQ_LANDING	32
#define SW_IRQ_TRAMP	48

#endif
