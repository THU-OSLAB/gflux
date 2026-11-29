/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_STRING_H
#define _ASM_GFLUX_STRING_H

#include_next <asm/string.h>

/* uos supplies its own strlen outside allocator sanitizer builds. */
#if defined(CONFIG_GFLUX_HOST_UOS) && !defined(CONFIG_KASAN) && !defined(CONFIG_KMSAN)
#define __HAVE_ARCH_STRLEN
#endif

#endif
