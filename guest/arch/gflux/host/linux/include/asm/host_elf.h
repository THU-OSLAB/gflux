/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_ELF_H
#define _ASM_GFLUX_HOST_ELF_H

#define arch_elf_interpreter(path) \
	(gflux_elf_interpreter && *gflux_elf_interpreter ? \
	 gflux_elf_interpreter : (path))

extern const char *gflux_elf_interpreter;

#define ELF_HWCAP gflux_elf_hwcap
#define ELF_HWCAP2 gflux_elf_hwcap2

#endif /* _ASM_GFLUX_HOST_ELF_H */
