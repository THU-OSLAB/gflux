#ifndef _GFLUX_KMOD_CHARDEV_H
#define _GFLUX_KMOD_CHARDEV_H

#include <gflux/linux/abi.h>

struct gflux_mm_ctx;
struct gflux_proc;

extern __read_mostly struct gflux_shm *gflux_shm;

int gflux_thread_irq_bind(void);

#endif /* _GFLUX_KMOD_CHARDEV_H */
