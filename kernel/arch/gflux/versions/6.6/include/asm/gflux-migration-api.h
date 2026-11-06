/* SPDX-License-Identifier: GPL-2.0 */
static inline bool gflux_is_migration_pte(pte_t pte)
{
	return is_migration_entry(pte_to_swp_entry(pte));
}

static inline bool gflux_migration_read_matches(pte_t pte, unsigned long pfn)
{
	swp_entry_t entry = pte_to_swp_entry(pte);

	return is_migration_entry(entry) && !is_writable_migration_entry(entry) &&
		swp_offset_pfn(entry) == pfn;
}
