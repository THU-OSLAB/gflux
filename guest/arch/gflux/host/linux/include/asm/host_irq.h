/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_LINUX_HOST_IRQ_H
#define _GFLUX_LINUX_HOST_IRQ_H

/* Bit zero is the guest interrupt-enable flag for this Linux worker. */
unsigned long flux_host_irq_flags(void);
unsigned long flux_host_irq_save(void);
void flux_host_irq_enable(void);

#ifndef CONFIG_GFLUX_UINTR
void flux_host_idle_init(void);
#endif

long flux_host_irq_post(int fd, unsigned int vector);
long flux_host_irq_claim(int fd);

#endif
