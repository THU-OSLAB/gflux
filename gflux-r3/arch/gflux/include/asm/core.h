/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_CORE_H
#define _ASM_GFLUX_CORE_H
#include <linux/types.h>

/* Current CPU, preemption disabled; the polling receiver counts as one task. */
bool gflux_core_has_other_work(void);
#endif
