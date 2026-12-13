/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ENTRY_IDT_H
#define _GFLUX_ENTRY_IDT_H
#include <asm/desc_defs.h>

int gflux_build_idt(struct desc_ptr *host_desc, gate_desc *idt);
#endif
