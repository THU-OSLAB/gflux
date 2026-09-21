#ifndef _ASM_GFLUX_IRQ_H
#define _ASM_GFLUX_IRQ_H

#define IRQ_STATUS_BITS (sizeof(long) * 8)
#define NR_IRQS ((int)(IRQ_STATUS_BITS * IRQ_STATUS_BITS))

#define GFLUX_IRQ_BASE (NR_IRQS - 128)
#define GFLUX_IRQ_IPI GFLUX_IRQ_BASE

#endif
