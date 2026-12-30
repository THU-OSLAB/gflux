#include <gflux/layout.h>
/* SPDX-License-Identifier: GPL-2.0 */
#include <asm/vmlinux.lds.h>
#include <asm/thread_info.h>
#include <asm/page.h>
#include <asm/cache.h>
#include <linux/export.h>

#define RO_EXCEPTION_TABLE_ALIGN	16

OUTPUT_FORMAT("elf64-x86-64")
ENTRY(gflux_guest_exports)
jiffies = jiffies_64;

PHDRS {
	text PT_LOAD FLAGS(5);
	rodata PT_LOAD FLAGS(4);
	data PT_LOAD FLAGS(6);
	init PT_LOAD FLAGS(5);
	initdata PT_LOAD FLAGS(6);
}

SECTIONS
{
		. = GFLUX_IMAGE_BASE;
	.text : AT(ADDR(.text) - LOAD_OFFSET) ALIGN(PAGE_SIZE) {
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

	/* Constant pages are shared. Linux updates some of the tables
	 * collected by RO_DATA during initialization, including __ex_table.
	 */
	.gflux.constants : {
		__start_rodata = .;
		*(.rodata) *(.rodata.*)
		*(.data.rel.ro.local*) *(.data.rel.ro*)
	} :rodata
	. = ALIGN(PAGE_SIZE);
	.got : { *(.got) *(.got.plt) } :data
#define __start_rodata __gflux_reloc_rodata
	RO_DATA(PAGE_SIZE)
#undef __start_rodata
	. = ALIGN(PAGE_SIZE);

	/* Data */
	.data : AT(ADDR(.data) - LOAD_OFFSET) ALIGN(THREAD_SIZE) {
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

#ifdef CONFIG_SMP
	. = ALIGN(PAGE_SIZE);
	GFLUX_PERCPU_SECTION(L1_CACHE_BYTES, , :data)
#endif

	. = ALIGN(PAGE_SIZE);
	__init_begin = .;
	INIT_TEXT_SECTION(PAGE_SIZE) :init
	. = ALIGN(PAGE_SIZE);
	INIT_DATA_SECTION(16) :initdata
	. = ALIGN(PAGE_SIZE);
	__init_end = .;

	BSS_SECTION(0, 0, 0)

	. = ALIGN(PAGE_SIZE);
	_end = .;

	STABS_DEBUG
	DWARF_DEBUG

	DISCARDS
}
