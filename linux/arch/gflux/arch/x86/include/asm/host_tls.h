/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_X86_HOST_TLS_H
#define _ASM_FLUX_X86_HOST_TLS_H

static inline u64 flux_host_fsbase(void)
{
#ifdef CONFIG_SMP
	return flux_host_fsbases[raw_smp_processor_id()];
#else
	return flux_host_fsbases[0];
#endif
}

static inline u64 flux_host_call_save_fsbase(void)
{
	unsigned long fsbase;

	asm volatile("rdfsbase %0" : "=r"(fsbase));

	return fsbase;
}

static inline void flux_host_call_restore_fsbase(u64 fsbase)
{
	asm volatile("wrfsbase %0" : : "r"(fsbase));
}


#define FLUX_HOST_CALL_BEGIN(__flags, __fsbase)            \
	u64 __fsbase = flux_host_call_save_fsbase();       \
	flux_host_call_restore_fsbase(flux_host_fsbase())

#define FLUX_HOST_CALL_END(__flags, __fsbase) \
	flux_host_call_restore_fsbase(__fsbase)

#endif /* _ASM_FLUX_X86_HOST_TLS_H */
