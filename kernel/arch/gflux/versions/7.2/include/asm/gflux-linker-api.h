/* SPDX-License-Identifier: GPL-2.0 */
/* Keep the LibOS load image and its explicit per-CPU program header. */
#define GFLUX_PERCPU_SECTION(cacheline, vaddr, phdr) \
	__per_cpu_load = .; \
	.data..percpu vaddr : AT(__per_cpu_load - LOAD_OFFSET) { \
		PERCPU_INPUT(cacheline) \
	} phdr \
	. = __per_cpu_load + SIZEOF(.data..percpu);

#define GFLUX_INIT_STACK_ALIASES __start_init_task = __start_init_stack; __end_init_task = __end_init_stack;
