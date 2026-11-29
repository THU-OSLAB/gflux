#ifndef _GFLUX_VMLINUX_LDS_H
#define _GFLUX_VMLINUX_LDS_H

/* we encode our own __ro_after_init section */
#define RO_AFTER_INIT_DATA

#ifdef __MINGW32__
#define RODATA_SECTION .rdata
#endif

#include <asm-generic/vmlinux.lds.h>
/* Keep the guest load image and its explicit per-CPU program header. */
#define GFLUX_PERCPU_SECTION(cacheline, vaddr, phdr) \
	__per_cpu_load = .; \
	.data..percpu vaddr : AT(__per_cpu_load - LOAD_OFFSET) { \
		PERCPU_INPUT(cacheline) \
	} phdr \
	. = __per_cpu_load + SIZEOF(.data..percpu);

#define GFLUX_INIT_STACK_ALIASES __start_init_task = __start_init_stack; __end_init_task = __end_init_stack;

#endif
