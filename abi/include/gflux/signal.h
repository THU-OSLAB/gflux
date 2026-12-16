/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_SIGNAL_H
#define _GFLUX_LINUX_SIGNAL_H

#define GFLUX_SIGNAL_STACK_SLOTS 64

/*
 * The manager queues this signal to the host process as a doorbell into the
 * guest. It stays away from SIGUSR1/SIGUSR2, which applications use heavily.
 * The queued value carries the operation in bits 0-7 and its signal number
 * in bits 8-15.
 */
#define GFLUX_SIGNAL_CTRL_DOORBELL 64
#define GFLUX_SIGNAL_CTRL_KILL 1

static inline unsigned int gflux_signal_ctrl_op(unsigned int value)
{
	return value & 0xff;
}

static inline unsigned int gflux_signal_ctrl_signo(unsigned int value)
{
	return (value >> 8) & 0xff;
}

#endif
