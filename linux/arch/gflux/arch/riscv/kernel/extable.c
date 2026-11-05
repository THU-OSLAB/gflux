// SPDX-License-Identifier: GPL-2.0
#include <linux/extable.h>
#include <linux/errno.h>
#include <asm/ptrace.h>
#include <asm/extable.h>
#include <asm/asm-extable.h>

int fixup_exception(struct pt_regs *regs, int trap, unsigned long error,
		    unsigned long address)
{
	const struct exception_table_entry *entry =
		search_exception_tables(regs->epc);
	unsigned int reg;
	unsigned long *values = (unsigned long *)&regs->user;

	if (!entry)
		return 0;
	if (entry->type == EX_TYPE_UACCESS_ERR_ZERO) {
		reg = entry->data & 31;
		if (reg)
			values[reg] = -EFAULT;
		reg = (entry->data >> 5) & 31;
		if (reg)
			values[reg] = 0;
	} else if (entry->type != EX_TYPE_FIXUP) {
		return 0;
	}
	regs->epc = (unsigned long)&entry->fixup + entry->fixup;
	return 1;
}
