// SPDX-License-Identifier: GPL-2.0-or-later
/* Keep the upstream decoder/tables, adding missing shared-library encodings
 * only in gFlux. No generic Linux opcode-map fork or decode-error bypass.
 */
#include <asm/insn.h>
#include <asm/insn_compat.h>

static insn_attr_t linux_avx_attribute(insn_byte_t opcode, insn_byte_t map,
				     insn_byte_t prefix);
#define inat_get_avx_attribute linux_avx_attribute
#include "../../x86/lib/inat.c"
#undef inat_get_avx_attribute

insn_attr_t inat_get_avx_attribute(insn_byte_t opcode, insn_byte_t map,
				 insn_byte_t prefix)
{
	insn_attr_t attr = linux_avx_attribute(opcode, map, prefix);

	if (!attr && map == 3 && prefix == INAT_PFX_OPNDSZ && gflux_fma4_opcode(opcode))
		return INAT_MODRM | INAT_MAKE_IMM(INAT_IMM_BYTE) | INAT_VEXOK | INAT_VEXONLY;
	return attr;
}
