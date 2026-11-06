/* SPDX-License-Identifier: GPL-2.0 */
static __always_inline struct vdso_data *__arch_get_k_vdso_data(void)
{
	return GFLUX_VDSO_KERNEL_DATA;
}
#define __arch_get_k_vdso_data __arch_get_k_vdso_data
