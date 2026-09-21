#ifndef _GFLUX_H
#define _GFLUX_H

/*
 * Public umbrella header for the gFlux userspace runtime.
 *
 * The API surface is split into smaller headers by responsibility, but
 * existing code can continue to include <gflux.h> or "gflux.h". Kernel/UAPI
 * compatibility headers are intentionally reached through <kernel/...>.
 */
#include <gflux/base.h>
#include <gflux/launch.h>
#include <gflux/net.h>
#include <gflux/runtime.h>
#include <gflux/syscall.h>
#include <utils.h>
#include <utils/fs.h>
#include <utils/sysctl.h>

#endif
