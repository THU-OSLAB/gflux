/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_SIGNAL_H
#define _ASM_GFLUX_SIGNAL_H

#ifdef CONFIG_X86_64

#ifndef __ASSEMBLY__
#include <linux/linkage.h>

/* Most things should be clean enough to redefine this at will, if care
   is taken to make libc match.  */

#define _NSIG 64

#define _NSIG_BPW 64

#define _NSIG_WORDS (_NSIG / _NSIG_BPW)

typedef unsigned long old_sigset_t; /* at least 32 bits */

typedef struct {
	unsigned long sig[_NSIG_WORDS];
} sigset_t;

#endif /* __ASSEMBLY__ */
#include <uapi/asm/signal.h>
#ifndef __ASSEMBLY__

#define __ARCH_HAS_SA_RESTORER

#include <asm/x86/asm.h>
#include <uapi/asm/sigcontext.h>

#undef __HAVE_ARCH_SIG_BITOPS
#endif /* __ASSEMBLY__ */

#else
#error "Only x86_64 is supported in gFlux"
#endif


#include <linux/types.h>
#include <linux/llist.h>

#ifdef CONFIG_GFLUX_RUNC
int gflux_exec_init(void);
void gflux_exec_wake(void);
void gflux_exec_record_init_status(int status);
#else
static inline int gflux_exec_init(void)
{
	return 0;
}

static inline void gflux_exec_wake(void)
{
}

static inline void gflux_exec_record_init_status(int status)
{
}
#endif


#endif /* _ASM_GFLUX_SIGNAL_H */
