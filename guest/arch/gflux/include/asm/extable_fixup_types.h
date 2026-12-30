/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_EXTABLE_FIXUP_TYPES_H
#define _ASM_GFLUX_EXTABLE_FIXUP_TYPES_H

/*
 * Exception-table entry data word layout: low byte selects the fixup type,
 * bits 12..15 hold optional register-clearing flags.
 */
#define EX_DATA_TYPE_MASK		((int)0x000000FF)
#define EX_DATA_FLAG_MASK		((int)0x0000F000)

#define EX_DATA_FLAG_SHIFT		12
#define EX_DATA_FLAG(flag)		((flag) << EX_DATA_FLAG_SHIFT)

/* Flags */
#define EX_FLAG_CLEAR_AX		EX_DATA_FLAG(1)
#define EX_FLAG_CLEAR_DX		EX_DATA_FLAG(2)
#define EX_FLAG_CLEAR_AX_DX		EX_DATA_FLAG(3)

/* Fixup types handled by fixup_exception() */
#define EX_TYPE_NONE			0
#define EX_TYPE_DEFAULT			1
#define EX_TYPE_FAULT			2
#define EX_TYPE_UACCESS			3
#define EX_TYPE_COPY			4
#define EX_TYPE_FAULT_MCE_SAFE		15

#endif /* _ASM_GFLUX_EXTABLE_FIXUP_TYPES_H */
