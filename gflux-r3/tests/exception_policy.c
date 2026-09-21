// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdio.h>
#include <asm/exception.h>

int main(void)
{
	_Static_assert(sizeof(struct gflux_exception) == 3 * sizeof(__u64),
		       "exception metadata must contain three hardware words");
	/* A write-protected hardware PTE in a writable VMA must reach COW. */
	assert(!gflux_fault_access_error(GFLUX_PF_PRESENT | GFLUX_PF_WRITE, 1, 1, 0));
	assert(gflux_fault_access_error(GFLUX_PF_PRESENT | GFLUX_PF_WRITE, 1, 0, 0));
	assert(!gflux_fault_access_error(0, 1, 0, 0));
	assert(gflux_fault_access_error(0, 0, 0, 0));
	assert(gflux_fault_access_error(GFLUX_PF_PRESENT, 1, 1, 1));
	assert(gflux_fault_access_error(GFLUX_PF_INSTRUCTION, 1, 1, 0));
	assert(!gflux_fault_access_error(GFLUX_PF_INSTRUCTION, 0, 0, 1));
	assert(gflux_fault_access_error(GFLUX_PF_PKEY | GFLUX_PF_WRITE, 1, 1, 1));
	/* CPL3 is shared by both logical domains; U/S must not change VMA policy. */
	for (unsigned long error = 0; error < (GFLUX_PF_PKEY << 1); error++)
		for (unsigned int permissions = 0; permissions < 8; permissions++)
			assert(gflux_fault_access_error(error, permissions & 1, permissions & 2, permissions & 4) ==
			       gflux_fault_access_error(error ^ GFLUX_PF_USER, permissions & 1, permissions & 2, permissions & 4));
	puts("gflux direct exception permission policy passed");
	return 0;
}
