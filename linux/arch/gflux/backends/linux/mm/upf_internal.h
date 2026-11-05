/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_UPF_MM_INTERNAL_H
#define _FLUX_UPF_MM_INTERNAL_H

#include <asm/upf.h>

/* The owning Linux mm/PTE lock retains the table descriptor during updates. */
struct flux_upf_leaf flux_upf_leaf_for_pointer(pte_t *pte);

/* Publish only empty, same-table slots while the owning mm/PTE locks are held. */
void flux_upf_publish_anon_ptes(unsigned long address, pte_t *pte,
				const pte_t *entries, unsigned int nr);

#endif
