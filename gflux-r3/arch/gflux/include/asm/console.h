/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_CONSOLE_H
#define _ASM_GFLUX_CONSOLE_H

#include <linux/types.h>
#include <uapi/asm/gflux_oci.h>

int gflux_cons_install_boot_stdio(void);
int gflux_cons_install_session(u32 session_id);

#endif /* _ASM_GFLUX_CONSOLE_H */
