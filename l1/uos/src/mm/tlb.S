/* SPDX-License-Identifier: MIT */

.section .text, "ax"
.code64

.set INVPCID_SINGLE_CONTEXT, 1

.global gflux_invpcid_address
.type gflux_invpcid_address, @function
gflux_invpcid_address:
	xorl %eax, %eax
	invpcid (%rdi), %rax
	ret
.size gflux_invpcid_address, . - gflux_invpcid_address

.global gflux_invpcid_single_context
.type gflux_invpcid_single_context, @function
gflux_invpcid_single_context:
	movl $INVPCID_SINGLE_CONTEXT, %eax
	invpcid (%rdi), %rax
	ret
.size gflux_invpcid_single_context, . - gflux_invpcid_single_context

.global gflux_invpcid_all_contexts
.type gflux_invpcid_all_contexts, @function
gflux_invpcid_all_contexts:
	movl $2, %eax
	invpcid (%rdi), %rax
	ret
.size gflux_invpcid_all_contexts, . - gflux_invpcid_all_contexts

.section .note.GNU-stack,"",@progbits
