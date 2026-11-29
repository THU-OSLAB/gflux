// SPDX-License-Identifier: GPL-2.0
#define COMPILE_OFFSETS
#include <linux/kbuild.h>
#include <linux/sched.h>
#include <asm/ptrace.h>
#include <asm/offset_types.h>

void asm_offsets(void);

void asm_offsets(void)
{
#include <asm/offsets.inc>
}
