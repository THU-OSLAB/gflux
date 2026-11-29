/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_SIGNAL_H
#define _ASM_GFLUX_SIGNAL_H

#ifdef CONFIG_GFLUX_HOST_LINUX
#ifdef CONFIG_X86_64

#ifndef __ASSEMBLY__
#include <linux/linkage.h>

/* Most things should be clean enough to redefine this at will, if care
   is taken to make libc match.  */

#define _NSIG 64

#define _NSIG_BPW 64

#define _NSIG_WORDS (_NSIG / _NSIG_BPW)

typedef unsigned long old_sigset_t; /* at least 32 bits */

typedef struct {
	unsigned long sig[_NSIG_WORDS];
} sigset_t;

#endif /* __ASSEMBLY__ */
#include <uapi/asm/signal.h>
#ifndef __ASSEMBLY__

#define __ARCH_HAS_SA_RESTORER

#include <asm/asm.h>
#include <uapi/asm/sigcontext.h>

#undef __HAVE_ARCH_SIG_BITOPS
#endif /* __ASSEMBLY__ */

#else
#error "Only x86_64 is supported in gflux"
#endif
#else
#ifdef CONFIG_X86_64

#ifndef __ASSEMBLY__
#include <linux/linkage.h>

/* Most things should be clean enough to redefine this at will, if care
   is taken to make libc match.  */

#define _NSIG 64

#define _NSIG_BPW 64

#define _NSIG_WORDS (_NSIG / _NSIG_BPW)

typedef unsigned long old_sigset_t; /* at least 32 bits */

typedef struct {
	unsigned long sig[_NSIG_WORDS];
} sigset_t;

#endif /* __ASSEMBLY__ */
#include <uapi/asm/signal.h>

#ifndef __ASSEMBLY__

#define __ARCH_HAS_SA_RESTORER

#include <asm/asm.h>

#include <uapi/asm/sigcontext.h>

#undef __HAVE_ARCH_SIG_BITOPS
#endif /* __ASSEMBLY__ */

#else
#error "Only x86_64 is supported in gflux"
#endif
#endif

#include <linux/types.h>
#include <linux/llist.h>
#ifdef CONFIG_GFLUX_HOST_LINUX
struct pt_regs;
struct gflux_deferred_fault {
	unsigned long address;
	unsigned long error;
	int code;
	int signal;
};

void gflux_take_deferred_fault(struct gflux_deferred_fault *fault);
void gflux_complete_user_fault(struct pt_regs *regs,
			      const struct gflux_deferred_fault *fault);
void gflux_complete_kernel_fault(struct pt_regs *regs,
				const struct gflux_deferred_fault *fault);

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

#ifdef CONFIG_GFLUX_RUNC
int gflux_exec_init(void);
void gflux_exec_wake(void);
void gflux_exec_record_init_status(int status);
#else
static inline int gflux_exec_init(void)
{
	return 0;
}

static inline void gflux_exec_wake(void)
{
}

static inline void gflux_exec_record_init_status(int status)
{
}
#endif
#endif

#endif /* _ASM_GFLUX_SIGNAL_H */
