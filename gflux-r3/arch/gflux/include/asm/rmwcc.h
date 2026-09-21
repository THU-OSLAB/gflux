#ifndef _ASM_GFLUX_RMWcc
#define _ASM_GFLUX_RMWcc

#ifdef CONFIG_X86_64
#include <asm/x86/rmwcc.h>
#else
#error "Unsupported architecture for rmwcc.h"
#endif

#endif