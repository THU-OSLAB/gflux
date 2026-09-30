/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_EXEC_IMAGE_H
#define _UAPI_GFLUX_EXEC_IMAGE_H

/* arch_prctl: arg2 is an O_PATH fd for a read-only virtiofs mount root.
 * CAP_SYS_ADMIN asserts that its host export is immutable for the VM lifetime.
 * This is a publication contract, not detection of external host writes.
 */
#define ARCH_GFLUX_IMMUTABLE_EXEC 0x47460001

#endif
