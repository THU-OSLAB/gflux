/* SPDX-License-Identifier: GPL-2.0 */
#define SW(field) PER_CPU_VAR(gflux_switcher_cpu + field)

/* Input: key in DX. Output: root in R8. Preserve the ioctl arguments. */
.macro FIND_ROOT miss
	/* Only a host-installed key can select a root. Zero is the boot
	 * binding. A miss takes the regular ioctl with fd, cmd and key.
	 */
	testq	%rdx, %rdx
	jz	\miss
	movq	SW(SW_SELF), %r8
	addq	$SW_ROOTS, %r8
	movl	$SW_ROOT_COUNT, %r9d
.Lfind_root_\@:
	cmpq	ROOT_KEY(%r8), %rdx
	je	.Lfound_\@
	addq	$(1 << SW_ROOT_SHIFT), %r8
	decl	%r9d
	jnz	.Lfind_root_\@
	xorl	%r8d, %r8d
	jmp	\miss
.Lfound_\@:
.endm
