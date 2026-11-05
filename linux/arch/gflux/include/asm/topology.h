/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_GFLUX_TOPOLOGY_H
#define __ASM_GFLUX_TOPOLOGY_H

#include <linux/nodemask.h>

#include <asm-generic/numa.h>
#include <asm-generic/topology.h>

#ifdef CONFIG_SMP
void gflux_topology_init(void);
void gflux_topology_cpu_init(unsigned int cpu);
#endif

#endif
