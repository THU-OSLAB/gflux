// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <vdso/datapage.h>
#include <asm/vdso.h>
#include <asm/runtime.h>

bool gflux_vdso_shared_page(const struct page *page)
{
	if (gflux_vdso_exec_page(page))
		return true;
	if (page == virt_to_page(vdso_k_time_data))
		return true;
	if (IS_ENABLED(CONFIG_VDSO_GETRANDOM) &&
	    page == virt_to_page(vdso_k_rng_data))
		return true;
	return false;
}
