#ifndef _GFLUX_ASM_FUTEX_H
#define _GFLUX_ASM_FUTEX_H

#ifdef CONFIG_X86_64
#include <asm/x86/futex.h>
#else
#error "Unsupported architecture for futex implemtations"
#endif

#endif /* _GFLUX_ASM_FUTEX_H */