/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_KMOD_COMPAT_POSTED_IRQ_H
#define _FLUX_KMOD_COMPAT_POSTED_IRQ_H

struct module;
typedef void (*flux_posted_irq_fn)(void);

struct flux_posted_irq {
	flux_posted_irq_fn *slot;
	flux_posted_irq_fn previous;
	flux_posted_irq_fn handler;
	struct module *owner;
};

int flux_posted_irq_claim(struct flux_posted_irq *irq,
			  flux_posted_irq_fn handler);
void flux_posted_irq_forward(const struct flux_posted_irq *irq);
void flux_posted_irq_release(struct flux_posted_irq *irq);

#endif /* _FLUX_KMOD_COMPAT_POSTED_IRQ_H */
