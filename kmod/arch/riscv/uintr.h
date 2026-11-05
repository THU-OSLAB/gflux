/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_RISCV_KMOD_UINTR_H
#define _FLUX_RISCV_KMOD_UINTR_H

#include <flux/host_abi.h>

struct file;
struct uintr_percpu {
};
int uintr_setup_percpu(struct file *file, unsigned long arg);
void uintr_file_release(struct file *file);
int uintr_take_frame_fault(unsigned long arg);
int uintr_init(void);
void uintr_exit(void);
#endif
