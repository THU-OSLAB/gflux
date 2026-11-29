#ifndef _FLUX_KMOD_DEV_H
#define _FLUX_KMOD_DEV_H

#include <flux/host_abi.h>

struct flux_mm_ctx;
struct flux_proc;

extern __read_mostly struct flux_shm *flux_shm;

int flux_worker_irq_bind(void);

#endif /* _FLUX_KMOD_DEV_H */
