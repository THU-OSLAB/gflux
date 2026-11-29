/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_TIME_H
#define _ASM_GFLUX_HOST_TIME_H
struct timespec64;
unsigned long long gflux_host_monotonic_ns(void);
int gflux_host_read_persistent_clock(struct timespec64 *time);
#endif
