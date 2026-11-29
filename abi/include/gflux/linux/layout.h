/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_LAYOUT_H
#define _GFLUX_LINUX_LAYOUT_H
#define GFLUX_RODATA_ADDR 0x100000
#define GFLUX_PHYS_BASE 0x700000000000UL
#define GFLUX_VMALLOC_START 0x100000000000UL
#define GFLUX_VMALLOC_END 0x200000000000UL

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
#define GFLUX_RETURN_ADDR 0x101000
#define GFLUX_RETURN_PAGE_SIZE 4096
#define GFLUX_RETURN_SLOT_SIZE 64
#define GFLUX_RETURN_SLOT_CAPACITY \
	(GFLUX_RETURN_PAGE_SIZE / GFLUX_RETURN_SLOT_SIZE)
#define GFLUX_SYSCALL_RETURN_ADDR \
	(GFLUX_RETURN_ADDR + GFLUX_RETURN_PAGE_SIZE)

#define GFLUX_SYSCALL_FLAGS_STACK_SHIFT 13
#define GFLUX_SYSCALL_FLAGS_STACK_SIZE (1 << GFLUX_SYSCALL_FLAGS_STACK_SHIFT)
#define GFLUX_SYSCALL_FLAGS_STACK_ADDR \
	(GFLUX_SYSCALL_RETURN_ADDR + GFLUX_RETURN_PAGE_SIZE)
#define GFLUX_SYSCALL_FLAGS_ADDR \
	(GFLUX_SYSCALL_FLAGS_STACK_ADDR + GFLUX_RETURN_PAGE_SIZE)
#define GFLUX_RETURN_AREA_SIZE \
	(2 * GFLUX_RETURN_PAGE_SIZE + \
	 GFLUX_RETURN_SLOT_CAPACITY * GFLUX_SYSCALL_FLAGS_STACK_SIZE)

#define GFLUX_RUNTIME_END (GFLUX_RETURN_ADDR + GFLUX_RETURN_AREA_SIZE)

#endif
