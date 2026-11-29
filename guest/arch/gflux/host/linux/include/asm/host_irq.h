/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_LINUX_HOST_IRQ_H
#define _GFLUX_LINUX_HOST_IRQ_H

/* Bit zero is the guest interrupt-enable flag for this Linux host thread. */
unsigned long gflux_host_irq_flags(void);
unsigned long gflux_host_irq_save(void);
void gflux_host_irq_enable(void);

void gflux_host_idle_init(void);

long gflux_host_irq_post(int fd, unsigned int vector);
long gflux_host_irq_claim(int fd);

#endif
