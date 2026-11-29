/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_SIGNAL_H
#define _GFLUX_LINUX_SIGNAL_H

#define FLUX_SIGNAL_STACK_SLOTS 64

#define FLUX_WORKER_IRQ_SIGNAL      62
#define FLUX_WORKER_TIMER_SIGNAL    63
#define FLUX_WORKER_IRQ_VECTORS     8

/* Signal zero denotes a timer event for the guest entry. */
#define GFLUX_NATIVE_EVENT_TIMER 0
#define GFLUX_NATIVE_EVENT_WORKER_IRQ (-1)

enum flux_signal_ctrl_op {
	FLUX_SIGNAL_CTRL_NONE = 0,
	FLUX_SIGNAL_CTRL_KILL = 1,
	FLUX_SIGNAL_CTRL_EXEC = 2,
	FLUX_SIGNAL_CTRL_RESOURCE = 3,
};

/*
 * Host-side runc/exec control uses a queued signal as a doorbell into Flux.
 * Keep it away from SIGUSR1/SIGUSR2: applications and tests legitimately use
 * those signals heavily, and mixing them with the control plane corrupts Flux
 * siginfo/targeting semantics under signal-flooding workloads.
 */
#define FLUX_SIGNAL_CTRL_DOORBELL 64
#define FLUX_SIGNAL_CTRL_DOORBELL_STR "64"

#define FLUX_SIGNAL_CTRL_OP_MASK 0xffu
#define FLUX_SIGNAL_CTRL_SIGNO_SHIFT 8
#define FLUX_SIGNAL_CTRL_SIGNO_MASK 0xffu
#define FLUX_SIGNAL_CTRL_ARG_SHIFT 16
#define FLUX_SIGNAL_CTRL_ARG_MASK 0xffffu

static inline unsigned int
flux_signal_ctrl_pack(unsigned int op, unsigned int signo, unsigned int arg)
{
	return ((op & FLUX_SIGNAL_CTRL_OP_MASK) |
		((signo & FLUX_SIGNAL_CTRL_SIGNO_MASK)
		 << FLUX_SIGNAL_CTRL_SIGNO_SHIFT) |
		((arg & FLUX_SIGNAL_CTRL_ARG_MASK)
		 << FLUX_SIGNAL_CTRL_ARG_SHIFT));
}

static inline unsigned int flux_signal_ctrl_op(unsigned int value)
{
	return value & FLUX_SIGNAL_CTRL_OP_MASK;
}

static inline unsigned int flux_signal_ctrl_signo(unsigned int value)
{
	return (value >> FLUX_SIGNAL_CTRL_SIGNO_SHIFT) &
	       FLUX_SIGNAL_CTRL_SIGNO_MASK;
}

static inline unsigned int flux_signal_ctrl_arg(unsigned int value)
{
	return (value >> FLUX_SIGNAL_CTRL_ARG_SHIFT) &
	       FLUX_SIGNAL_CTRL_ARG_MASK;
}

#endif
