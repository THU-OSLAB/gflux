/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_TOPOLOGY_H
#define _ASM_GFLUX_HOST_TOPOLOGY_H

#ifdef CONFIG_SMP
void gflux_topology_init(void);
void gflux_topology_cpu_init(unsigned int cpu);
#endif

#endif /* _ASM_GFLUX_HOST_TOPOLOGY_H */
