/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_HOOK_H
#define _GFLUX_KMOD_HOOK_H

#include <linux/atomic.h>
#include <linux/ftrace.h>


#define GFLUX_HOOK(_name, _func, _orig) \
	{                                 \
		.name = (_name),            \
		.func = (_func),            \
		.orig = (_orig),            \
		.address = 0,               \
	}

struct gflux_ftrace_hook {
	const char *name;
	void *func;
	void *orig;
	unsigned long address;
	struct ftrace_ops ops;
};

struct gflux_hook_group {
	const char *name;
	struct gflux_ftrace_hook *hooks;
	size_t nr_hooks;
};

extern int gflux_hook_group_install(struct gflux_hook_group *group);
extern int gflux_hook_group_remove(struct gflux_hook_group *group);

#endif /* _GFLUX_KMOD_HOOK_H */
