/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_CHECK_H
#define _ASM_GFLUX_CHECK_H

#include <linux/bug.h>

/* Flux Domain is trusted. Internal construction assertions must not become
 * repeated production admission. Never use this for App-derived permission
 * decisions, allocation failures, or synchronization/lifetime transitions.
 * The disabled form intentionally does not evaluate diagnostic operands.
 */
#if defined(CONFIG_GFLUX_SELFTEST) || defined(CONFIG_DEBUG_VM)
#define GFLUX_BUG_ON(condition) BUG_ON(condition)
#else
#define GFLUX_BUG_ON(condition) do { } while (0)
#endif

#endif
