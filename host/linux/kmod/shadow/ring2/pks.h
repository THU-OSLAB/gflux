/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_RING2_PKS_H
#define _GFLUX_RING2_PKS_H

#define PKS_TSS_IST		36
#include "entry/pks.h"

#ifndef __ASSEMBLY__
struct gflux_mm_ctx;
struct gflux_switcher_cpu;
void gflux_pks_select_root(struct gflux_switcher_cpu *sw);

int gflux_pks_init_tss(void);
void gflux_pks_free_tss(void);
long gflux_pks_revoke(u32 key, unsigned long va, unsigned long nr, u64 epoch);
int gflux_pks_map_cpu(struct gflux_mm_ctx *ctx, int cpu);
int gflux_entry_page(struct gflux_mm_ctx *ctx, unsigned long va,
		     unsigned long pa, pgprot_t prot);

#endif
#endif
