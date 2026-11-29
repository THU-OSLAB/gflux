#ifdef CONFIG_GFLUX_L1_LINUX
#include "../backends/linux/kernel/vmlinux.lds.S"
#else
/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/export.h>

#include <asm/vmlinux.lds.h>
#include <asm/thread_info.h>
#include <asm/page.h>
#include <asm/cache.h>

#define LOAD_OFFSET 0x700000000000

#define RO_EXCEPTION_TABLE_ALIGN	16

OUTPUT_FORMAT("elf64-x86-64")

ENTRY(gflux_entry)
#define GFLUX_IMAGE_BASE (LOAD_OFFSET + 0x04000000)

jiffies = jiffies_64;

PHDRS {
	text PT_LOAD FLAGS(5);          /* R_E */
	rodata PT_LOAD FLAGS(4);        /* R__ */
	data PT_LOAD FLAGS(6);          /* RW_ */
#ifdef CONFIG_X86_64
#ifdef CONFIG_SMP
	percpu PT_LOAD FLAGS(6);        /* RW_ */
#endif
	init PT_LOAD FLAGS(5);          /* R_E */
	initdata PT_LOAD FLAGS(6);      /* RW_ */
#endif
	note PT_NOTE FLAGS(0);          /* ___ */
}

SECTIONS
{
	. = GFLUX_IMAGE_BASE;
	/*
	 * Keep all text symbols in the same section, including init, to keep
	 * kallsyms partially working - at least for functions. This
	 * allows us to get non-bogus stack traces.
	 */
	/* Text and read-only data */
	.text : AT(ADDR(.text) - LOAD_OFFSET) {
		_text = . ;
		_stext = .;
		text = . ;

		TEXT_TEXT
		SCHED_TEXT
		LOCK_TEXT
		IRQENTRY_TEXT
		SOFTIRQENTRY_TEXT

		_etext = .;
	} :text
	. = ALIGN(PAGE_SIZE);

	.rodata.start ALIGN(PAGE_SIZE) : { } :rodata
	RO_DATA(PAGE_SIZE)
	. = ALIGN(PAGE_SIZE);
	/* Fully linked const pointer tables need no per-instance relocation. */
	.rodata.rel : AT(ADDR(.rodata.rel) - LOAD_OFFSET) {
		*(.data.rel.ro.local) *(.data.rel.ro.local.*)
		*(.data.rel.ro) *(.data.rel.ro.*)
	} :rodata
	. = ALIGN(PAGE_SIZE);
	/* The built-in archive is an immutable input to each rootfs unpacker. */
	.init.ramfs : AT(ADDR(.init.ramfs) - LOAD_OFFSET) {
		INIT_RAM_FS
	} :rodata
	. = ALIGN(PAGE_SIZE);

	/* Data */
	.data : AT(ADDR(.data) - LOAD_OFFSET) {
		/* Start of data section */
		_sdata = .;

		/* init_task */
		INIT_TASK_DATA(THREAD_SIZE)
		GFLUX_INIT_STACK_ALIASES

		PAGE_ALIGNED_DATA(PAGE_SIZE)

		CACHELINE_ALIGNED_DATA(L1_CACHE_BYTES)

		DATA_DATA
		CONSTRUCTORS

		/* rarely changed data like cpu maps */
		READ_MOSTLY_DATA(L1_CACHE_BYTES)

		/* End of data section */
		_edata = .;
	} :data

	/* Init code and data - will be freed after init */
	. = ALIGN(PAGE_SIZE);
	.init.begin : AT(ADDR(.init.begin) - LOAD_OFFSET) {
		__init_begin = .; /* paired with __init_end */
	}

#if defined(CONFIG_X86_64) && defined(CONFIG_SMP)
	/*
	 * percpu offsets are zero-based on SMP.  PERCPU_VADDR() changes the
	 * output PHDR, so the next output section - .init.text - should
	 * start another segment - init.
	 */
	. = ALIGN(PAGE_SIZE);
	GFLUX_PERCPU_SECTION(L1_CACHE_BYTES, 0, :percpu)
#endif

	INIT_TEXT_SECTION(PAGE_SIZE)
#ifdef CONFIG_X86_64
	:init
#endif

	. = ALIGN(PAGE_SIZE);
	.init.data : AT(ADDR(.init.data) - LOAD_OFFSET) {
		INIT_DATA
		INIT_SETUP(16)
		INIT_CALLS
		CON_INITCALL
	}
#ifdef CONFIG_X86_64
	:initdata
#endif

	. = ALIGN(PAGE_SIZE);

	/* freed after init ends here */
	.init.end : AT(ADDR(.init.end) - LOAD_OFFSET) {
		__init_end = .;
	}

	BSS_SECTION(0, 0, 0)

	. = ALIGN(PAGE_SIZE);
	_end = .;

#ifdef CONFIG_GFLUX_COMPACT_CODE
	/* The zero-VMA per-CPU segment is reached via GOT entries, not PC32. */
	ASSERT(_end - _text < 0x80000000, "gFlux compact image exceeds PC-relative reach")
#endif

	STABS_DEBUG
	DWARF_DEBUG

	DISCARDS
}

#endif /* CONFIG_GFLUX_L1_LINUX */
