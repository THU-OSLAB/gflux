/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_INSN_COMPAT_H
#define _ASM_GFLUX_INSN_COMPAT_H

/* AMD publication 43479 rev. 3.04, FMA4 instruction encodings:
 * VEX.66.0F3A, ModRM plus /is4 (one trailing register-selector byte).
 * All twenty opcodes below are absent from Linux 6.6's attribute map.
 * This describes encoding, not whether the current CPU can execute FMA4.
 */
static inline int gflux_fma4_opcode(unsigned char opcode)
{
	switch (opcode & 0xfc) {
	case 0x5c: /* VFMADDSUB / VFMSUBADD, packed single/double */
	case 0x68: /* VFMADD, packed/scalar single/double */
	case 0x6c: /* VFMSUB */
	case 0x78: /* VFNMADD */
	case 0x7c: /* VFNMSUB */
		return 1;
	default:
		return 0;
	}
}

#endif
