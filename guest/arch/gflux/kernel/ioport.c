// SPDX-License-Identifier: GPL-2.0
/* Native port-I/O policy; no host syscall or shared CPL3 IOPL escalation. */
#include <linux/capability.h>
#include <linux/security.h>
#include <linux/syscalls.h>

#include <asm/syscalls.h>

#ifdef CONFIG_GFLUX_MPK
#include <linux/kernel.h>
#include <linux/uaccess.h>

#include <asm/exception.h>
#include <asm/insn.h>
#include <asm/ioport.h>
#endif

#define GFLUX_IOPORT_COUNT 65536UL

SYSCALL_DEFINE1(gflux_iopl, unsigned int, level)
{
	if (level > 3)
		return -EINVAL;

	if (level > 0) {
		if (!capable(CAP_SYS_RAWIO) ||
		    security_locked_down(LOCKDOWN_IOPORT))
			return -EPERM;
	}

	return -EOPNOTSUPP;
}

SYSCALL_DEFINE3(gflux_ioperm, unsigned long, from, unsigned long, num, int,
		turn_on)
{
	if ((from + num <= from) || (from + num > GFLUX_IOPORT_COUNT))
		return -EINVAL;

	if (turn_on &&
	    (!capable(CAP_SYS_RAWIO) ||
	     security_locked_down(LOCKDOWN_IOPORT)))
		return -EPERM;

	return -EOPNOTSUPP;
}


#ifdef CONFIG_GFLUX_MPK
/* Recognize and reject port I/O until host exposes a scoped native capability. */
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

#endif
