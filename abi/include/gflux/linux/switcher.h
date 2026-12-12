/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_SWITCHER_H
#define _GFLUX_LINUX_SWITCHER_H

/*
 * Contract between the guest kernel and the host module's switcher.
 *
 * Each host thread owns one page-aligned struct gflux_thread_state in the host
 * process, registered once with GFLUX_DEV_IO_THREAD_STATE. To run the
 * application the guest writes its registers into frame, sets the kernel_*
 * fields and executes SYSCALL with RAX = GFLUX_HYPERCALL_RUN. The switcher
 * runs the application on the application page table of the guest process
 * that the host thread currently executes. When the application traps, the
 * switcher stores its registers in frame and the reason in exit, vector,
 * error_code and address, and resumes the guest kernel at kernel_entry with
 * RSP = kernel_sp and the kernel_* TLS bases; all other registers are
 * undefined. The hypercall returns only if the host thread runs no guest
 * process, with RAX = -ENOEXEC.
 *
 * Guest events (timer, IPIs, queued host signals) are bits in pending. The
 * module never interrupts guest kernel code: the guest takes events when it
 * enables interrupts, when the application stops with GFLUX_EXIT_EVENT, and
 * when HALT returns.
 */

/* Low 32 bits are not a host system call number. */
#define GFLUX_HYPERCALL_RUN 0x67660000
/* Resume the guest kernel context captured by GFLUX_EXIT_KERNEL_EXCEPTION. */
#define GFLUX_HYPERCALL_KERNEL_RET 0x67660001
/* Leave CPL2 for the host process before publishing status and closing the mm. */
#define GFLUX_HYPERCALL_LEAVE 0x67660002
/* Select a resident application address space. Arguments match ioctl(fd, ASPACE_BIND, key). */
#define GFLUX_HYPERCALL_BIND 0x67660003
/* Revoke a local range (aspace, va, pages, epoch). On -EAGAIN the
 * caller still owns the full request and submits the regular batch.
 */
#define GFLUX_HYPERCALL_REVOKE 0x67660004

/* Guest kernel segment selectors at CPL2; DPL=2 in the host GDT. */
#define GFLUX_RING2_CS 0x92   /* host GDT entry 18, DPL=2, L=1, 64-bit code */
#define GFLUX_RING2_DS 0x9a   /* host GDT entry 19, DPL=2, data/SS */

#ifndef __ASSEMBLY__
#include <linux/ioctl.h>
#include <linux/types.h>

#include <gflux/linux/mmap.h>

#define GFLUX_RUN_PUBLISH_MAX_PAGES 16

/* Guest input until RUN; the host clears count and marks failed entries. */
struct gflux_run_publish {
	__u64 epoch;
	__u32 aspace_id;
	__u32 count;
	__u32 retry;
	/* Set by the switcher when CPL2 must use RUN to select the app root. */
	__u32 switch_root;
	struct gflux_pte_op entries[GFLUX_PTE_MAX_ENTRIES];
};

_Static_assert(sizeof(struct gflux_run_publish) == 792, "gflux_run_publish size");

/*
 * Register layout of struct pt_regs in the guest, followed by the application
 * GS base. The FS base is not part of the frame: the guest kernel keeps the
 * running task's application FS base loaded and the switcher never switches it.
 */
struct gflux_user_frame {
	__u64 r15;
	__u64 r14;
	__u64 r13;
	__u64 r12;
	__u64 bp;
	__u64 bx;
	__u64 r11;
	__u64 r10;
	__u64 r9;
	__u64 r8;
	__u64 cx;
	__u64 dx;
	__u64 si;
	__u64 di;
	__u64 ax;
	__u64 orig_ax;
	__u64 irq_vector;
	__u64 ip;
	__u64 flags;
	__u64 sp;
	__u64 gsbase;
};

enum gflux_exit {
	/* The application executed SYSCALL; frame.ax holds the number. */
	GFLUX_EXIT_SYSCALL = 1,
	/* The application raised exception vector with error_code; address is CR2. */
	GFLUX_EXIT_EXCEPTION = 2,
	/* Guest events are pending; frame holds the interrupted application. */
	GFLUX_EXIT_EVENT = 3,
	/*
	 * An exception interrupted the guest kernel. frame holds the kernel
	 * context; the guest fixes it up and resumes with
	 * GFLUX_HYPERCALL_KERNEL_RET. Ring2 uses its own fault frame and IRETQ.
	 */
	GFLUX_EXIT_KERNEL_EXCEPTION = 4,
};

/* Guest vectors; bit n of struct gflux_thread_state.pending is vector n. */
enum {
	GFLUX_IRQ_VECTOR_TIMER = 1,
	GFLUX_IRQ_VECTOR_SIGNAL = 2,
	/* IPI vectors start here and occupy the rest of the bitmap. */
	GFLUX_IRQ_VECTOR_IPI = 3,
};

/* A kernel fault must not overwrite the interrupted application frame. */
struct gflux_kernel_fault {
	__u64 entry;
	__u64 exit;
	__u64 vector;
	__u64 error;
	__u64 address;
	struct gflux_user_frame frame;
};

struct gflux_thread_state {
	struct gflux_user_frame frame;
	/* Why the application stopped; written by the switcher. */
	__u64 exit;
	__u64 vector;
	__u64 error_code;
	__u64 address;
	/* Bit n set means guest vector n is pending; the guest clears with xchg. */
	__u64 pending;
	/* Guest CPU served by this host thread; set before registration. */
	__u64 cpu;
	/* Where the guest kernel resumes when the application stops. */
	__u64 kernel_entry;
	__u64 kernel_sp;
	__u64 kernel_gsbase;
	struct gflux_run_publish publish;
	/*
	 * Owned by the guest: set before IRETQ to the application. The
	 * application cannot write it; ring3 hosts ignore it.
	 */
	__u64 in_app;
	/* Host-mm return point for IRQs and Linux signal delivery. */
	__u64 host_entry;
	__u64 host_sp;
	struct gflux_kernel_fault fault;
};

_Static_assert(__builtin_offsetof(struct gflux_thread_state, publish) == 240, "publish offset");
_Static_assert(__builtin_offsetof(struct gflux_thread_state, in_app) == 1032, "in_app offset");
_Static_assert(sizeof(struct gflux_thread_state) == 1264, "gflux_thread_state size");


#define GFLUX_DEV_IO_THREAD_STATE _IO(0x1000, 0x50)
#define GFLUX_DEV_IO_HALT         _IO(0x1000, 0x52)
/* Post guest vector (arg >> 32) to the host thread of guest CPU (arg & 0xffffffff). */
#define GFLUX_DEV_IO_POST         _IO(0x1000, 0x53)
/* Raise the timer vector on the calling host thread after arg ns; 0 cancels. */
#define GFLUX_DEV_IO_TIMER        _IO(0x1000, 0x54)
#endif /* __ASSEMBLY__ */

#endif
