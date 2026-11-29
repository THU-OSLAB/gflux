/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_TEST_NOTIFY_FRAME_H
#define _GFLUX_TEST_NOTIFY_FRAME_H

#include <linux/types.h>

#define GFLUX_REG_R15_OFFSET 0U
#define GFLUX_REG_RAX_OFFSET 112U
#define GFLUX_REG_ORIG_AX_OFFSET 120U
#define GFLUX_REG_IRQ_VECTOR_OFFSET 128U
#define GFLUX_REG_RIP_OFFSET 136U
#define GFLUX_REG_RFLAGS_OFFSET 144U
#define GFLUX_REG_RSP_OFFSET 152U
#define GFLUX_REGS_SIZE 160U

/* PUSH_ALL plus orig_ax and the four-word synthetic UINTR tail. */
struct gflux_test_regs {
	__u64 r15;
	__u64 r14;
	__u64 r13;
	__u64 r12;
	__u64 rbp;
	__u64 rbx;
	__u64 r11;
	__u64 r10;
	__u64 r9;
	__u64 r8;
	__u64 rcx;
	__u64 rdx;
	__u64 rsi;
	__u64 rdi;
	__u64 rax;
	__u64 orig_ax;
	__u64 irq_vector;
	__u64 rip;
	__u64 rflags;
	__u64 rsp;
};

#define GFLUX_ASSERT_REG_OFFSET(member, expected) \
	_Static_assert(__builtin_offsetof(struct gflux_test_regs, member) == \
		       (expected), #member " offset changed")

GFLUX_ASSERT_REG_OFFSET(r15, GFLUX_REG_R15_OFFSET);
GFLUX_ASSERT_REG_OFFSET(rax, GFLUX_REG_RAX_OFFSET);
GFLUX_ASSERT_REG_OFFSET(orig_ax, GFLUX_REG_ORIG_AX_OFFSET);
GFLUX_ASSERT_REG_OFFSET(irq_vector, GFLUX_REG_IRQ_VECTOR_OFFSET);
GFLUX_ASSERT_REG_OFFSET(rip, GFLUX_REG_RIP_OFFSET);
GFLUX_ASSERT_REG_OFFSET(rflags, GFLUX_REG_RFLAGS_OFFSET);
GFLUX_ASSERT_REG_OFFSET(rsp, GFLUX_REG_RSP_OFFSET);
_Static_assert(sizeof(struct gflux_test_regs) == GFLUX_REGS_SIZE,
	       "gflux ring-3 register frame size changed");

#endif /* _GFLUX_TEST_NOTIFY_FRAME_H */
