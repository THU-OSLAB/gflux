/* SPDX-License-Identifier: GPL-2.0 */
/* Reuse upstream's disabled-CET helpers; gFlux does not advertise CET. */
#ifdef CONFIG_X86_USER_SHADOW_STACK
#error "gFlux XOL needs a shadow-stack implementation before enabling CET"
#endif
#include <asm/shstk.h>

#define gflux_insn_is_vector insn_is_avx_or_xop
