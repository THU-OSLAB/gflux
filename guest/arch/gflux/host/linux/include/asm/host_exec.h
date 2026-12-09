/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_EXEC_H
#define _ASM_GFLUX_HOST_EXEC_H

/* The host process selects the ELF interpreter of the guest image. */
#define arch_elf_interpreter(path) \
	(gflux_elf_interpreter && *gflux_elf_interpreter ? \
	 gflux_elf_interpreter : (path))

extern const char *gflux_elf_interpreter;

#endif /* _ASM_GFLUX_HOST_EXEC_H */
