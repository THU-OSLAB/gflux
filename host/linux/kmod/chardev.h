#ifndef _FLUX_KMOD_CHARDEV_H
#define _FLUX_KMOD_CHARDEV_H

#include <gflux/linux/abi.h>

struct flux_mm_ctx;
struct flux_proc;

extern __read_mostly struct flux_shm *flux_shm;

int flux_worker_irq_bind(void);

#endif /* _FLUX_KMOD_CHARDEV_H */
