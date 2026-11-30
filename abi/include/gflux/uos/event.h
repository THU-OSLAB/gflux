/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_EVENT_H
#define _UAPI_GFLUX_EVENT_H

/* Bit indices in the switcher's per-CPU pending word, NOT x86 IDT vectors.
 * 0 is unassigned to Linux; 2 is the retired signal doorbell. 40..63 are
 * unassigned. Keep these literal definitions: the host generates its
 * constants from this file.
 */
#define GFLUX_EVENT_TIMER 1
#define GFLUX_EVENT_IPI_BASE 3
#define GFLUX_EVENT_CONSOLE 7
#define GFLUX_EVENT_DEVICE_BASE 8
#define GFLUX_EVENT_DEVICE_COUNT 32
#define GFLUX_EVENT_BITS 64

#ifndef __ASSEMBLY__
enum gflux_ipi_type {
	GFLUX_IPI_RESCHED = 0,
	GFLUX_IPI_CALLFUNC,
	GFLUX_IPI_TICKBC,
	GFLUX_IPI_SHUTDOWN,
	GFLUX_IPI_NR,
};

_Static_assert(GFLUX_EVENT_TIMER < GFLUX_EVENT_IPI_BASE, "timer/IPI overlap");
_Static_assert(GFLUX_EVENT_IPI_BASE + GFLUX_IPI_NR == GFLUX_EVENT_CONSOLE,
	       "IPI/console boundary");
_Static_assert(GFLUX_EVENT_CONSOLE + 1 == GFLUX_EVENT_DEVICE_BASE,
	       "console/device boundary");
_Static_assert(GFLUX_EVENT_DEVICE_BASE + GFLUX_EVENT_DEVICE_COUNT <= GFLUX_EVENT_BITS,
	       "event bits exhausted");
#endif
#endif
