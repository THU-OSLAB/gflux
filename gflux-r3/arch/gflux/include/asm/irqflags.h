#ifndef _ASM_GFLUX_HARDIRQ_H
#define _ASM_GFLUX_HARDIRQ_H

#ifdef CONFIG_X86_64
#include <asm/x86/irqflags.h>
#else
#error "Unsupported architecture"
#endif

#endif