/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_GFLUX_NUMA_H
#define __ASM_GFLUX_NUMA_H

#include <asm/topology.h>
#include <asm-generic/numa.h>

#ifdef CONFIG_GFLUX_HOST_LINUX
extern int gflux_max_nodes;
#else
extern int gflux_max_nodes;
#endif

#endif	/* __ASM_GFLUX_NUMA_H */
