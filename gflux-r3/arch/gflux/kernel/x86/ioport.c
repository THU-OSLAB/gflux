// SPDX-License-Identifier: GPL-2.0
/* Recognize and reject port I/O until R0 exposes a scoped native capability. */
#include <linux/kernel.h>
#include <linux/uaccess.h>
#include <asm/insn.h>
#include <asm/ioport.h>
#include <asm/exception.h>

static bool io_prefix(const struct insn *insn, u8 prefix)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(insn->prefixes.bytes); i++)
		if (insn->prefixes.bytes[i] == prefix)
			return true;
	return false;
}

bool gflux_io_is_insn(const struct insn *insn)
{
	u8 op = insn->opcode.bytes[0];

	/* VEX/EVEX stores an opcode-map selector in the prefix. Its one-byte
	 * opcode is not a legacy IN/OUT/INS/OUTS (e.g. VPXOR has byte ef).
	 */
	return !insn->vex_prefix.nbytes && insn->opcode.nbytes == 1 && !io_prefix(insn, 0xf0) &&
	       ((op >= 0xe4 && op <= 0xe7) || (op >= 0xec && op <= 0xef) ||
		(op >= 0x6c && op <= 0x6f));
}

static void io_general_fault(int *sig, siginfo_t *si, struct gflux_exception *exception)
{
	*sig = si->si_signo = SIGSEGV;
	si->si_code = SI_KERNEL;
	si->si_addr = NULL;
	exception->vector = GFLUX_TRAP_GP;
	exception->address = 0;
	exception->error = 0;
}

bool gflux_io_handle(int *sig, siginfo_t *si, struct pt_regs *regs,
		     struct gflux_exception *exception, const struct insn *insn)
{
	io_general_fault(sig, si, exception);
	return false;
}

bool gflux_io_exception(int *sig, siginfo_t *si, struct pt_regs *regs,
			struct gflux_exception *exception)
{
	u8 bytes[MAX_INSN_SIZE];
	struct insn insn;
	unsigned long remaining;

	pagefault_disable();
	remaining = copy_from_user(bytes, (void __user *)regs->ip, sizeof(bytes));
	pagefault_enable();
	if (insn_decode(&insn, bytes, sizeof(bytes) - remaining, INSN_MODE_64) ||
	    !gflux_io_is_insn(&insn))
		return false;
	return gflux_io_handle(sig, si, regs, exception, &insn);
}
