/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_GFLUX_TOPOLOGY_H
#define __ASM_GFLUX_TOPOLOGY_H

#include <linux/nodemask.h>
#ifdef CONFIG_GFLUX_HOST_LINUX
#include <asm-generic/numa.h>
#endif

#ifndef CONFIG_GFLUX_HOST_LINUX
#include <asm-generic/numa.h>
#endif
#include <asm-generic/topology.h>
#ifndef CONFIG_GFLUX_HOST_LINUX
#ifdef CONFIG_SMP
void gflux_topology_init(void);
void gflux_topology_cpu_init(unsigned int cpu);
#endif
#endif

#endif
