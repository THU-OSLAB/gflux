/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_X86_HOST_TLS_H
#define _ASM_GFLUX_X86_HOST_TLS_H

static inline u64 gflux_host_fsbase(void)
{
#ifdef CONFIG_SMP
	return gflux_host_fsbases[raw_smp_processor_id()];
#else
	return gflux_host_fsbases[0];
#endif
}

static inline u64 gflux_host_call_save_fsbase(void)
{
	unsigned long fsbase;

	asm volatile("rdfsbase %0" : "=r"(fsbase));

	return fsbase;
}

static inline void gflux_host_call_restore_fsbase(u64 fsbase)
{
	asm volatile("wrfsbase %0" : : "r"(fsbase));
}


#define GFLUX_HOST_CALL_BEGIN(__flags, __fsbase)            \
	u64 __fsbase = gflux_host_call_save_fsbase();       \
	gflux_host_call_restore_fsbase(gflux_host_fsbase())

#define GFLUX_HOST_CALL_END(__flags, __fsbase) \
	gflux_host_call_restore_fsbase(__fsbase)

#endif /* _ASM_GFLUX_X86_HOST_TLS_H */
