/* SPDX-License-Identifier: MIT */

.section .text, "ax"
.code64

.set INVPCID_SINGLE_CONTEXT, 1

.global gflux_invpcid_single_context
.type gflux_invpcid_single_context, @function
gflux_invpcid_single_context:
	movl $INVPCID_SINGLE_CONTEXT, %eax
	invpcid (%rdi), %rax
	ret
.size gflux_invpcid_single_context, . - gflux_invpcid_single_context

.section .note.GNU-stack,"",@progbits

