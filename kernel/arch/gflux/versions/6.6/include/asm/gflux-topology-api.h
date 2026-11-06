/* SPDX-License-Identifier: GPL-2.0 */
#define GFLUX_TOPOLOGY_MASK_ARGS int cpu
#define GFLUX_CACHE_DOMAIN_FLAGS SD_SHARE_PKG_RESOURCES
#define GFLUX_CACHE_DOMAIN { .mask = cache_mask, .sd_flags = cache_flags, SD_INIT_NAME(LLC) }
#define GFLUX_NODE_DOMAIN { .mask = node_mask, SD_INIT_NAME(NODE) }
