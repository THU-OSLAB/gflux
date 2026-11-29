#ifndef _ASM_GFLUX_IRQ_H
#define _ASM_GFLUX_IRQ_H

#define IRQ_STATUS_BITS (sizeof(long) * 8)
#define NR_IRQS ((int)(IRQ_STATUS_BITS * IRQ_STATUS_BITS))

/* Fixed Linux IRQ descriptor among otherwise dynamically allocated IRQs.
 * This is neither a software notification bit nor an x86 IDT vector.
 */
#define GFLUX_IRQ_IPI (NR_IRQS - 128)

#endif
