/* SPDX-License-Identifier: GPL-2.0 */
#define GFLUX_TOPOLOGY_MASK_ARGS struct sched_domain_topology_level *level, int cpu
#define GFLUX_CACHE_DOMAIN_FLAGS SD_SHARE_LLC
#define GFLUX_CACHE_DOMAIN SDTL_INIT(cache_mask, cache_flags, LLC)
#define GFLUX_NODE_DOMAIN SDTL_INIT(node_mask, NULL, NODE)
