/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_THREAD_INFO_H
#define _ASM_GFLUX_HOST_THREAD_INFO_H

#ifdef CONFIG_KASAN
#define KASAN_STACK_ORDER 1
#else
#define KASAN_STACK_ORDER 0
#endif

/* Thread information allocation.  */
#define THREAD_SIZE_ORDER (4 + KASAN_STACK_ORDER)
#define THREAD_SIZE (PAGE_SIZE << THREAD_SIZE_ORDER)

#define TIF_NOTSC			21	/* RDTSC should fault in userspace */
#define _TIF_NOTSC		(1 << TIF_NOTSC)

#ifndef __ASSEMBLY__
void disable_TSC(void);
void enable_TSC(void);
#endif

#endif /* _ASM_GFLUX_HOST_THREAD_INFO_H */
