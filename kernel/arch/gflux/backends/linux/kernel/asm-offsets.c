/* Dummy asm-offsets.c file. Required by kbuild and ready to be used - hint! */

#include <linux/kbuild.h>
#include <linux/sched.h>
#ifdef CONFIG_RISCV
#include <linux/entry-common.h>
#endif
#include <asm/ptrace.h>

void asm_offsets(void);

void asm_offsets(void)
{
#include <asm/offsets.inc>
}
