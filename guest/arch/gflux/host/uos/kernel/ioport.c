// SPDX-License-Identifier: GPL-2.0
/* Native port-I/O policy; no host syscall or shared CPL3 IOPL escalation. */
#include <linux/capability.h>
#include <linux/security.h>
#include <linux/syscalls.h>

#include <asm/syscalls.h>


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


