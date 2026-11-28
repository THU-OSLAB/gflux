/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_SIGNAL_ABI_DISPATCH_H
#define _FLUX_SIGNAL_ABI_DISPATCH_H

#if defined(__x86_64__)
#include <flux/arch/x86/signal_abi.h>
#else
#error "Unsupported Flux signal ABI"
#endif

#endif /* _FLUX_SIGNAL_ABI_DISPATCH_H */
