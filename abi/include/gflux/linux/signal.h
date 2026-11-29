/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_SIGNAL_H
#define _GFLUX_LINUX_SIGNAL_H

#define GFLUX_SIGNAL_STACK_SLOTS 64

#define GFLUX_THREAD_IRQ_SIGNAL      62
#define GFLUX_THREAD_TIMER_SIGNAL    63
#define GFLUX_THREAD_IRQ_VECTORS     8

/* Signal zero denotes a timer event for the guest entry. */
#define GFLUX_SIGNAL_EVENT_TIMER 0
#define GFLUX_SIGNAL_EVENT_THREAD_IRQ (-1)

enum gflux_signal_ctrl_op {
	GFLUX_SIGNAL_CTRL_NONE = 0,
	GFLUX_SIGNAL_CTRL_KILL = 1,
	GFLUX_SIGNAL_CTRL_EXEC = 2,
	GFLUX_SIGNAL_CTRL_RESOURCE = 3,
};

/*
 * Host-side runc/exec control uses a queued signal as a doorbell into gflux.
 * Keep it away from SIGUSR1/SIGUSR2: applications and tests legitimately use
 * those signals heavily, and mixing them with the control plane corrupts gflux
 * siginfo/targeting semantics under signal-flooding workloads.
 */
#define GFLUX_SIGNAL_CTRL_DOORBELL 64
#define GFLUX_SIGNAL_CTRL_DOORBELL_STR "64"

#define GFLUX_SIGNAL_CTRL_OP_MASK 0xffu
#define GFLUX_SIGNAL_CTRL_SIGNO_SHIFT 8
#define GFLUX_SIGNAL_CTRL_SIGNO_MASK 0xffu
#define GFLUX_SIGNAL_CTRL_ARG_SHIFT 16
#define GFLUX_SIGNAL_CTRL_ARG_MASK 0xffffu

static inline unsigned int
gflux_signal_ctrl_pack(unsigned int op, unsigned int signo, unsigned int arg)
{
	return ((op & GFLUX_SIGNAL_CTRL_OP_MASK) |
		((signo & GFLUX_SIGNAL_CTRL_SIGNO_MASK)
		 << GFLUX_SIGNAL_CTRL_SIGNO_SHIFT) |
		((arg & GFLUX_SIGNAL_CTRL_ARG_MASK)
		 << GFLUX_SIGNAL_CTRL_ARG_SHIFT));
}

static inline unsigned int gflux_signal_ctrl_op(unsigned int value)
{
	return value & GFLUX_SIGNAL_CTRL_OP_MASK;
}

static inline unsigned int gflux_signal_ctrl_signo(unsigned int value)
{
	return (value >> GFLUX_SIGNAL_CTRL_SIGNO_SHIFT) &
	       GFLUX_SIGNAL_CTRL_SIGNO_MASK;
}

static inline unsigned int gflux_signal_ctrl_arg(unsigned int value)
{
	return (value >> GFLUX_SIGNAL_CTRL_ARG_SHIFT) &
	       GFLUX_SIGNAL_CTRL_ARG_MASK;
}

#endif
