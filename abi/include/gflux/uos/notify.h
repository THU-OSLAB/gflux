/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_NOTIFY_H
#define _UAPI_GFLUX_NOTIFY_H

/* Bit indices in the shared pending word, NOT x86 IDT vectors.
 * 0 is unassigned to Linux; 2 is the retired signal doorbell. Bootstrap
 * probes may use those bits before Linux admission. 40..63 are unassigned.
 * Keep these literal definitions: host generates its constants from this file.
 */
#define GFLUX_NOTIFY_TIMER 1
#define GFLUX_NOTIFY_IPI_BASE 3
#define GFLUX_NOTIFY_CONSOLE 7
#define GFLUX_NOTIFY_DEVICE_BASE 8
#define GFLUX_NOTIFY_DEVICE_COUNT 32
#define GFLUX_NOTIFY_BITS 64

#ifndef __ASSEMBLY__
enum gflux_ipi_type {
	GFLUX_IPI_RESCHED = 0,
	GFLUX_IPI_CALLFUNC,
	GFLUX_IPI_TICKBC,
	GFLUX_IPI_SHUTDOWN,
	GFLUX_IPI_NR,
};

_Static_assert(GFLUX_NOTIFY_TIMER < GFLUX_NOTIFY_IPI_BASE, "timer/IPI overlap");
_Static_assert(GFLUX_NOTIFY_IPI_BASE + GFLUX_IPI_NR == GFLUX_NOTIFY_CONSOLE,
	       "IPI/console boundary");
_Static_assert(GFLUX_NOTIFY_CONSOLE + 1 == GFLUX_NOTIFY_DEVICE_BASE,
	       "console/device boundary");
_Static_assert(GFLUX_NOTIFY_DEVICE_BASE + GFLUX_NOTIFY_DEVICE_COUNT <= GFLUX_NOTIFY_BITS,
	       "notification bits exhausted");
#endif
#endif
