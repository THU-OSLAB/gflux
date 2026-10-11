/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_BOOT_PROFILE_H
#define _ASM_GFLUX_BOOT_PROFILE_H
#include <linux/types.h>
struct task_struct;
#ifdef CONFIG_GFLUX_BOOT_PROFILE
u64 gflux_boot_cycles(void);
void gflux_boot_mark(const char *name);
void gflux_boot_initcall(unsigned long fn, u64 start, u64 end, int ret);
void gflux_boot_console(u64 start, unsigned int bytes);
void gflux_boot_exec_complete(void);
void gflux_boot_switch(struct task_struct *prev, struct task_struct *next);
#else
static inline u64 gflux_boot_cycles(void) { return 0; }
static inline void gflux_boot_mark(const char *name) { }
static inline void gflux_boot_initcall(unsigned long fn, u64 start, u64 end, int ret) { }
static inline void gflux_boot_console(u64 start, unsigned int bytes) { }
static inline void gflux_boot_exec_complete(void) { }
static inline void gflux_boot_switch(struct task_struct *prev, struct task_struct *next) { }
#endif
#endif
