#ifndef _GFLUX_MPK_H
#define _GFLUX_MPK_H

#include <stddef.h>

struct gflux_mpk_cmp64;

#ifdef CONFIG_GFLUX_MPK
static inline void gflux_mpk_enter_kernel(void)
{
	__asm__ __volatile__("xor %%eax, %%eax\n\t"
			     "xor %%ecx, %%ecx\n\t"
			     "xor %%edx, %%edx\n\t"
			     ".byte 0x0f, 0x01, 0xef\n\t"
			     :
			     :
			     : "eax", "ecx", "edx", "memory");
}

int gflux_mpk_init(void);
int gflux_mpk_protect_kernel(void *addr, size_t len, int prot);
int gflux_mpk_protect_shared(void *addr, size_t len, int prot);
int gflux_mpk_scan_exec(const void *addr, size_t len, size_t *offset);
int gflux_mpk_handle_fault(int signum, void *ucontext,
			  struct gflux_mpk_cmp64 *cmp);
#else
static inline void gflux_mpk_enter_kernel(void)
{
}

static inline int gflux_mpk_init(void)
{
	return 0;
}

static inline int gflux_mpk_protect_kernel(void *addr, size_t len, int prot)
{
	return 0;
}

static inline int gflux_mpk_scan_exec(const void *addr, size_t len,
				     size_t *offset)
{
	return 0;
}

static inline int gflux_mpk_handle_fault(int signum, void *ucontext,
					struct gflux_mpk_cmp64 *cmp)
{
	return 0;
}

#endif

#endif /* _GFLUX_MPK_H */
