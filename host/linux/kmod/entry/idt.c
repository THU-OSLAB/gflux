// SPDX-License-Identifier: GPL-2.0
#include <linux/cpu.h>
#include <linux/static_call.h>
#include <asm/desc.h>
#include <asm/trapnr.h>
#include "frame.h"
#include "idt.h"

extern const char gflux_switcher_stubs[];
static void gate_set_offset(gate_desc *gate, unsigned long address)
{
	gate->offset_low = (u16)address;
	gate->offset_middle = (u16)(address >> 16);
	gate->offset_high = (u32)(address >> 32);
}

static bool gflux_host_gate_kept(int vector)
{
	if (IS_ENABLED(CONFIG_RING2))
		return false;
	return vector == X86_TRAP_NMI || vector == X86_TRAP_DB ||
	       vector == X86_TRAP_MC || vector == X86_TRAP_DF;
}

/*
 * Copy the host IDT and point every vector that can be raised under an
 * application root at its stub; each stub's patched direct jump enters the
 * host gate for ring 0 events and host IRQs. Ring2 also redirects IST gates.
 */
int __init gflux_build_idt(struct desc_ptr *host_desc, gate_desc *idt)
{
	const gate_desc *host = (const gate_desc *)host_desc->address;
	unsigned long addr;
	int i;

	/* Every patched host gate jump is a five-byte near jump. */
	for (i = 0; i < 256; i++) {
		long displacement = gate_offset(&host[i]) -
			((unsigned long)gflux_switcher_stubs + i * SW_STUB_SIZE + SW_IRQ_TRAMP + 5);

		if (!gflux_host_gate_kept(i) && host[i].bits.p &&
		    displacement != (s32)displacement)
			return -ERANGE;
	}
	memcpy(idt, host, PAGE_SIZE);
	cpus_read_lock();
	for (i = 0; i < 256; i++) {
		if (gflux_host_gate_kept(i))
			continue;
		addr = (unsigned long)gflux_switcher_stubs + i * SW_STUB_SIZE;
		if (host[i].bits.p)
			arch_static_call_transform((void *)(addr + SW_IRQ_TRAMP), NULL,
						   (void *)gate_offset(&host[i]), true);
		gate_set_offset(&idt[i], addr);
		if (i != X86_TRAP_BP && i != X86_TRAP_OF)
			idt[i].bits.dpl = 0;
	}
	cpus_read_unlock();
	return 0;
}
