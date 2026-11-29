/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_LAYOUT_H
#define _GFLUX_LINUX_LAYOUT_H
#define FLUX_RODATA_ADDR 0x100000
#define FLUX_PHYS_BASE 0x700000000000UL
#define FLUX_VMALLOC_START 0x100000000000UL
#define FLUX_VMALLOC_END 0x200000000000UL

/*
 * Per-CPU IRQ-entry and ordinary syscall-return frames live in separate pages
 * of one shared area. The application can read the return pages.
 *
 * Ordinary returns also need POPFQ without writing the application stack.
 * Each CPU gets a page pair after the slots: an application-writable IRQ
 * landing page followed by an application-read-only page containing the
 * flags word. RSP points at the first word of the latter page. The final
 * MOV/JMP return never writes below the application's saved RSP.
 */
#define FLUX_RETURN_ADDR 0x101000
#define FLUX_RETURN_PAGE_SIZE 4096
#define FLUX_RETURN_SLOT_SIZE 64
#define FLUX_RETURN_SLOT_CAPACITY \
	(FLUX_RETURN_PAGE_SIZE / FLUX_RETURN_SLOT_SIZE)
#define FLUX_SYSCALL_RETURN_ADDR \
	(FLUX_RETURN_ADDR + FLUX_RETURN_PAGE_SIZE)

#define FLUX_SYSCALL_FLAGS_STACK_SHIFT 13
#define FLUX_SYSCALL_FLAGS_STACK_SIZE (1 << FLUX_SYSCALL_FLAGS_STACK_SHIFT)
#define FLUX_SYSCALL_FLAGS_STACK_ADDR \
	(FLUX_SYSCALL_RETURN_ADDR + FLUX_RETURN_PAGE_SIZE)
#define FLUX_SYSCALL_FLAGS_ADDR \
	(FLUX_SYSCALL_FLAGS_STACK_ADDR + FLUX_RETURN_PAGE_SIZE)
#define FLUX_RETURN_AREA_SIZE \
	(2 * FLUX_RETURN_PAGE_SIZE + \
	 FLUX_RETURN_SLOT_CAPACITY * FLUX_SYSCALL_FLAGS_STACK_SIZE)

#define FLUX_RUNTIME_END (FLUX_RETURN_ADDR + FLUX_RETURN_AREA_SIZE)

#endif
