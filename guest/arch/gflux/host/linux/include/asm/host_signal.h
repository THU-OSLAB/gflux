/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_SIGNAL_H
#define _ASM_GFLUX_HOST_SIGNAL_H

#include <linux/types.h>
#include <linux/llist.h>

struct task_struct;
struct pid;

struct gflux_sig_entry {
	int sig_nr;
	int ctrl_op;
	unsigned int ctrl_arg;
	int sig_code;
	unsigned long sig_addr;
	bool sig_has_info;
	int sig_info_errno;
	int sig_info_pid;
	unsigned int sig_info_uid;
	struct pid *sig_pid;
	struct llist_node sig_node;
};

struct gflux_sig_list {
	struct llist_head pending;
};

struct llist_node *gflux_sig_take_batch(int cpu);
void gflux_signal_register_init_task(struct task_struct *task);
void gflux_signal_unregister_init_task(struct task_struct *task);
void gflux_agent_wake(void);

#ifdef CONFIG_GFLUX_RUNC
int gflux_exec_init(void);
void gflux_exec_wake(void);
void gflux_exec_record_init_status(int status);

#endif

#endif /* _ASM_GFLUX_HOST_SIGNAL_H */
