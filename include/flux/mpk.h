#ifndef _FLUX_MPK_H
#define _FLUX_MPK_H

#include <stddef.h>

struct flux_mpk_cmp64;

#if defined(CONFIG_GFLUX_MPK) || defined(CONFIG_GFLUX_RISCV_MPK)
#if defined(__x86_64__)
#include <flux/arch/x86/mpk.h>
#elif defined(__riscv)
#include <flux/arch/riscv/mpk.h>
#else
#error "Flux MPK is only implemented for x86-64"
#endif

int flux_mpk_init(void);
int flux_mpk_protect_kernel(void *addr, size_t len, int prot);
int flux_mpk_protect_shared(void *addr, size_t len, int prot);
int flux_mpk_scan_exec(const void *addr, size_t len, size_t *offset);
int flux_mpk_handle_fault(int signum, void *ucontext,
			  struct flux_mpk_cmp64 *cmp);
#else
static inline void flux_mpk_enter_kernel(void)
{
}

static inline int flux_mpk_init(void)
{
	return 0;
}

static inline int flux_mpk_protect_kernel(void *addr, size_t len, int prot)
{
	return 0;
}

static inline int flux_mpk_scan_exec(const void *addr, size_t len,
				     size_t *offset)
{
	return 0;
}

static inline int flux_mpk_handle_fault(int signum, void *ucontext,
					struct flux_mpk_cmp64 *cmp)
{
	return 0;
}

#endif

#endif /* _FLUX_MPK_H */
