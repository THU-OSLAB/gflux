/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_RING2_PKS_H
#define _GFLUX_RING2_PKS_H

#define PKS_TSS_IST		36
#define GFLUX_PKRS_MSR		0x6e1
#define GFLUX_PKRS_GUEST	0x21
#define GFLUX_CR4_PKS		(1UL << 24)

#ifndef __ASSEMBLY__
#include <linux/types.h>
#include <asm/pgtable_types.h>

struct gflux_mm_ctx;
struct gflux_switcher_cpu;
void gflux_pks_select_root(struct gflux_switcher_cpu *sw);

/* The host direct map keeps key zero. Linux user pkeys may be disabled. */
enum {
	GFLUX_KEY_GUEST = 1UL << _PAGE_BIT_PKEY_BIT0,
	GFLUX_KEY_SHARED_RO = 2UL << _PAGE_BIT_PKEY_BIT0,
};

int gflux_pks_init(void);
long gflux_pks_revoke(u32 key, unsigned long va, unsigned long nr, u64 epoch);
void gflux_pks_exit(void);
int gflux_pks_map_cpu(struct gflux_mm_ctx *ctx, int cpu);
int gflux_entry_page(struct gflux_mm_ctx *ctx, unsigned long va,
		     unsigned long pa, pgprot_t prot);

#endif
#endif
