/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/leafops.h>

static inline bool gflux_is_migration_pte(pte_t pte)
{
	return softleaf_is_migration(softleaf_from_pte(pte));
}

static inline bool gflux_migration_read_matches(pte_t pte, unsigned long pfn)
{
	softleaf_t entry = softleaf_from_pte(pte);

	return softleaf_is_migration(entry) && !softleaf_is_migration_write(entry) &&
		softleaf_to_pfn(entry) == pfn;
}
