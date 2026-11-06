// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <asm/vdso.h>
/* RV64 uses syscall clock reads and the fixed Flux signal-return gate. */
void __init flux_vdso_init(void)
{
}

int flux_map_vdso(struct mm_struct *mm)
{
	return 0;
}
