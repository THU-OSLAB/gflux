/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Application IDT stubs. The hardware frame's CS RPL selects the path:
 * 3 is the application, 2 the guest kernel, 0 is ring 0 under this root.
 */
.macro SWITCHER_STUB vector
	.if \vector < 32 && SW_HAS_ERROR(\vector)
	sw_frame = 8
	.else
	sw_frame = 0
	.endif
	.type gflux_stub_\@, @notype
gflux_stub_\@:
	UNWIND_HINT_IRET_REGS offset=sw_frame
	ENDBR
#ifdef CONFIG_GFLUX_DETACH
	.if \vector == GFLUX_DETACH_GATE
	jmp gflux_detach_call
	.else
#endif
	.if \vector == X86_TRAP_NMI || \vector == X86_TRAP_MC || \vector == X86_TRAP_DB || \vector == X86_TRAP_DF
	SWITCHER_IST \vector, .Lgate_\@
	.else
	testb $1, sw_frame+8(%rsp)
	jnz .Lapp_\@
	testb $2, sw_frame+8(%rsp)
	jnz .Lguest_\@
	jmp .Lgate_\@
.Lapp_\@:
	.if sw_frame == 0
	pushq $0
	.endif
	pushq $\vector
	jmp gflux_ring2_app_trap
.Lguest_\@:
	.if sw_frame == 0
	pushq $0
	.endif
	pushq $\vector
	jmp gflux_ring2_guest_trap
	.endif
#ifdef CONFIG_GFLUX_DETACH
	.endif
#endif
	.size gflux_stub_\@, . - gflux_stub_\@
	.if \vector >= 32
	.fill SW_IRQ_LANDING - (. - gflux_stub_\@), 1, 0x90
	.type gflux_irq_landing_\@, @notype
gflux_irq_landing_\@:
	UNWIND_HINT_IRET_REGS
	ENDBR
	xorl %eax, %eax
	swapgs
	.fill SW_IRQ_TRAMP - (. - gflux_stub_\@), 1, 0x90
	.size gflux_irq_landing_\@, . - gflux_irq_landing_\@
	.else
	.fill SW_IRQ_TRAMP - (. - gflux_stub_\@), 1, 0x90
	.endif
	.type gflux_host_gate_\@, @notype
gflux_host_gate_\@:
.Lgate_\@:
	UNWIND_HINT_IRET_REGS offset=sw_frame
	.byte 0xe9
	.long gflux_uninstalled_gate - (. + 4)
	.fill SW_STUB_SIZE - (. - gflux_stub_\@), 1, 0x90
	.size gflux_host_gate_\@, . - gflux_host_gate_\@
.endm
	.pushsection .text.stubs, "ax"
	.balign 4096, 0xcc
SYM_CODE_START(gflux_switcher_stubs)
	UNWIND_HINT_UNDEFINED
	vector = 0
	.rept 256
	SWITCHER_STUB vector
	vector = vector + 1
	.endr
SYM_CODE_END(gflux_switcher_stubs)
	.globl gflux_stubs_end
gflux_stubs_end:
SYM_CODE_START_LOCAL(gflux_uninstalled_gate)
	UNWIND_HINT_UNDEFINED
	ud2
SYM_CODE_END(gflux_uninstalled_gate)
	.popsection
