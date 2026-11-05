// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/bug.h>
#include <asm/processor.h>
#include <asm/uintr.h>
#include <uapi/asm/flux_ops.h>

extern struct flux_uipi_pcpu flux_uipi[];

void flux_uintr_send_uvec(int from, int to, int vector)
{
	volatile unsigned long *page;
	unsigned long packet;

	BUG_ON(from < 0 || from >= NR_CPUS || to < 0 || to >= NR_CPUS ||
	       vector < 0 || vector >= FLUX_UINTR_VEC_NR);
	page = READ_ONCE(flux_uipi[to].send_page);
	packet = READ_ONCE(flux_uipi[to].send_tid) << 32;
	BUG_ON(!page || !packet);
	packet |= vector;
	/* Publish ordinary memory before the device post, then order ACK reads. */
	asm volatile("fence rw,ow" ::: "memory");
	*page = packet;
	asm volatile("fence ow,rw" ::: "memory");
}
