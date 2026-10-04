/* SPDX-License-Identifier: GPL-2.0 */
#include <assert.h>
#include <stdio.h>
#include <asm/return_flags.h>

int main(void)
{
	unsigned long flags = X86_EFLAGS_RF | X86_EFLAGS_CF | X86_EFLAGS_DF | X86_EFLAGS_AC;

	assert(gflux_return_rf_flags(flags, 1, 1, 0, 0) == (flags & ~X86_EFLAGS_RF));
	assert(gflux_return_rf_flags(flags, 0, 1, 0, 0) == flags);
	assert(gflux_return_rf_flags(flags, 1, 0, 0, 0) == flags);
	assert(gflux_return_rf_flags(flags, 1, 1, 1, 0) == flags);
	assert(gflux_return_rf_flags(flags, 1, 1, 0, 1) == flags);
	flags |= X86_EFLAGS_TF;
	assert(gflux_return_rf_flags(flags, 1, 1, 0, 0) == flags);
	assert(gflux_return_rf_flags(X86_EFLAGS_TF, 1, 1, 0, 0) == X86_EFLAGS_TF);
	puts("gflux RF return policy passed: user_only=1 certified_only=1 tf=1 tracing=1 xol=1 other_flags=1");
	return 0;
}
