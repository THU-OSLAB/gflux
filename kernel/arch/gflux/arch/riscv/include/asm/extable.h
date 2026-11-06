/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_EXTABLE_H
#define _ASM_FLUX_RISCV_EXTABLE_H

struct exception_table_entry {
	int insn;
	int fixup;
	short type;
	short data;
};
struct pt_regs;
#define ARCH_HAS_RELATIVE_EXTABLE
int fixup_exception(struct pt_regs *regs, int trap, unsigned long error,
		    unsigned long address);
#endif
