/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_SEED_H
#define _ASM_GFLUX_SEED_H
#include <linux/types.h>
struct gflux_seed_state;
void gflux_seed_init(unsigned long address);
bool gflux_seed_admission(int *gates);
void gflux_seed_publish_admission(int gates);
/* Algorithm indices belong to this exact loaded Seed, never raw addresses. */
bool gflux_seed_raid6(unsigned int *gen, unsigned int *rec);
void gflux_seed_publish_raid6(unsigned int gen, unsigned int rec);
#endif
