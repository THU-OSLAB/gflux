/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_ELF_H
#define _ASM_FLUX_RISCV_ELF_H

#include <asm/ptrace.h>
#include <uapi/asm/hwcap.h>
#define elf_check_arch(x) ((x)->e_machine == EM_RISCV)
#define ELF_CLASS ELFCLASS64
#define ELF_DATA ELFDATA2LSB
#define ELF_ARCH EM_RISCV
#define ELF_EXEC_PAGESIZE 4096
#define ELF_ET_DYN_BASE 0x1400000000UL
#define ELF_PLATFORM "riscv64"
#define ARCH_HAS_SETUP_ADDITIONAL_PAGES 1
struct linux_binprm;
int arch_setup_additional_pages(struct linux_binprm *bprm, int uses_interp);
/* Only advertise register state that Flux can preserve across every entry. */
#define FLUX_RISCV_HWCAP                                                \
	(COMPAT_HWCAP_ISA_I | COMPAT_HWCAP_ISA_M | COMPAT_HWCAP_ISA_A | \
	 COMPAT_HWCAP_ISA_F | COMPAT_HWCAP_ISA_D | COMPAT_HWCAP_ISA_C)
#define ELF_HWCAP (flux_elf_hwcap & FLUX_RISCV_HWCAP)
#define ELF_HWCAP2 0
#define STACK_RND_MASK 0x3ffff
#define ELF_PLAT_INIT(regs, load_addr) \
	do {                           \
		(regs)->a0 = 0;        \
	} while (0)
#define arch_elf_interpreter(path)                       \
	(flux_elf_interpreter && *flux_elf_interpreter ? \
		 flux_elf_interpreter :                  \
		 (path))
extern const char *flux_elf_interpreter;
extern unsigned long flux_elf_hwcap;
extern unsigned long flux_elf_hwcap2;
typedef unsigned long elf_gregset_t[32];
typedef struct __riscv_d_ext_state elf_fpregset_t;
#define ELF_CORE_COPY_REGS(dst, regs) memcpy(dst, &(regs)->user, sizeof(dst));
struct task_struct;
int flux_elf_core_copy_task_regs(struct task_struct *task, elf_gregset_t *regs);
#define ELF_CORE_COPY_TASK_REGS(task, regs) \
	flux_elf_core_copy_task_regs(task, regs)
#endif
