// SPDX-License-Identifier: GPL-2.0
/* Included by platform.c to exercise the actual R0 registration gate. */
static void gflux_test_cpu_registration(const struct gflux_cpu_registration *config)
{
	struct gflux_cpu_registration invalid = *config;

	invalid.version++;
	BUG_ON(gflux_abi_register_cpu((unsigned long)&invalid) != -EINVAL);
	invalid = *config;
	invalid.size--;
	BUG_ON(gflux_abi_register_cpu((unsigned long)&invalid) != -EINVAL);
	invalid = *config;
	invalid.return_path.end = invalid.return_path.start;
	BUG_ON(gflux_abi_register_cpu((unsigned long)&invalid) != -EINVAL);
	invalid = *config;
	invalid.mpk = 2;
	BUG_ON(gflux_abi_register_cpu((unsigned long)&invalid) != -EINVAL);
}
