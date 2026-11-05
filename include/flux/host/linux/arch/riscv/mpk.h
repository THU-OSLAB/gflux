/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_RISCV_MPK_H
#define _UAPI_ASM_RISCV_MPK_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define MPK_SIGNAL_TAG 0x4d50000000000000ULL
#define MPK_SIGNAL_MASK 0xffff000000000000ULL
#define MPK_SIGNAL_UIE 1ULL
#define MPK_SIGNAL_MONITOR 2ULL
#define MPK_SIGNAL_UFAULT 4ULL
#define MPK_SIGNAL_CAUSE_SHIFT 8

struct mpk_setup {
	__u64 entry;
	__u64 scratch;
	__u64 signal_entry;
	__u64 app_pkru;
};

#define MPK_IOC_ENABLE _IOW('P', 0x40, struct mpk_setup)
#define MPK_IOC_SIGREDIRECT _IO('P', 0x41)
#define MPK_IOC_DISABLE _IO('P', 0x42)

#endif
