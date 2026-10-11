// SPDX-License-Identifier: GPL-2.0
/* Also compile with -DGFLUX_INSTALLED_UAPI against the exported headers. */
#ifdef GFLUX_INSTALLED_UAPI
#include <kernel/gflux/abi.h>
#include <kernel/gflux/boot.h>
#include <kernel/gflux/ops.h>
#include <kernel/gflux/context.h>
#include <kernel/gflux/path_stats.h>
#include <kernel/gflux/return.h>
#include <kernel/gflux/timer.h>
#include <kernel/gflux/runtime.h>
#include <kernel/gflux/fnet.h>
#include <kernel/gflux/cpu_stats.h>
#include <kernel/gflux/copy_bench.h>
#else
#include <uapi/gflux/abi.h>
#include <uapi/gflux/boot.h>
#include <uapi/gflux/ops.h>
#include <uapi/gflux/context.h>
#include <uapi/gflux/path_stats.h>
#include <uapi/gflux/return.h>
#include <uapi/gflux/timer.h>
#include <uapi/gflux/runtime.h>
#include <uapi/gflux/fnet.h>
#include <uapi/gflux/cpu_stats.h>
#include <uapi/gflux/copy_bench.h>
#endif

_Static_assert(sizeof(struct gflux_fnet_config) == 24, "FastNet config ABI size");
_Static_assert(_IOC_SIZE(GFLUX_COPY_BENCH) == sizeof(struct gflux_copy_bench),
	       "copy experiment ioctl size");
_Static_assert(__builtin_offsetof(struct gflux_fnet_config, reserved) == 20,
	       "FastNet reserved offset");
_Static_assert(_IOC_SIZE(GFLUX_FNET_ATTACH) == 24, "FastNet ioctl ABI size");
_Static_assert(GFLUX_BOOT_VERSION == 9, "native gate transport boot version");
_Static_assert(GFLUX_R0_SYSCALL_NOTIFY_POLL == 15 &&
	GFLUX_R0_SYSCALL_CPU_REGISTER == 6, "notification syscall numbers");
_Static_assert(GFLUX_NOTIFY_TIMER == 1 && GFLUX_NOTIFY_IPI_BASE == 3 &&
	GFLUX_IPI_RESCHED == 0 && GFLUX_IPI_NR == 4 &&
	GFLUX_NOTIFY_CONSOLE == 7 && GFLUX_NOTIFY_DEVICE_BASE == 8 &&
	GFLUX_NOTIFY_DEVICE_COUNT == 32 && GFLUX_NOTIFY_BITS == 64, "notification wire numbers");
_Static_assert(GFLUX_RUNTIME_HEADER_ADDR == 0x100000 &&
	GFLUX_RUNTIME_HEADER_BYTES == 4096, "application runtime header ABI");
_Static_assert(GFLUX_PATH_COUNTER_COUNT == 16, "counter ABI count");
_Static_assert(GFLUX_PATH_SYSCALLS == 0 && GFLUX_PATH_CONTEXT_RESUME == 1 &&
	GFLUX_PATH_EXCEPTIONS == 2 && GFLUX_PATH_NOTIFICATIONS == 3 &&
	GFLUX_PATH_MM_FENCES == 4 && GFLUX_PATH_MM_SWITCHES == 5 &&
	GFLUX_PATH_TLB_IPIS == 6 && GFLUX_PATH_NOTIFY_IPIS == 7 &&
	GFLUX_PATH_NOTIFY_POLLS == 8 && GFLUX_PATH_PAGE_FAULTS == 9 &&
	GFLUX_PATH_TIMER_SYSCALLS == 10 && GFLUX_PATH_PCID_HITS == 11 &&
	GFLUX_PATH_CR3_FLUSHES == 12 && GFLUX_PATH_TLB_ALL_FLUSHES == 13 &&
	GFLUX_PATH_NOTIFY_SENDS == 14 && GFLUX_PATH_NOTIFY_RETURNS == 15,
	"counter ABI indices");
_Static_assert(GFLUX_R0_SYSCALL_CONSOLE_READ == 1 &&
	GFLUX_R0_SYSCALL_CONSOLE_WRITE == 2 &&
	GFLUX_R0_SYSCALL_CONSOLE_SUBSCRIBE == 3 &&
	GFLUX_R0_SYSCALL_PATH_COUNTERS == 23 &&
	GFLUX_R0_SYSCALL_CPU_IDLE == 24 &&
	GFLUX_R0_SYSCALL_CPU_STATS == 25 &&
	GFLUX_R0_SYSCALL_IMAGE_PRIVATE == 26 &&
	GFLUX_R0_SYSCALL_NOTIFY_SEND == 0x100, "syscall wire numbers");
_Static_assert(sizeof(struct gflux_path_snapshot) == 144, "snapshot ABI");
_Static_assert(sizeof(struct gflux_return_context) == 184, "return context ABI");
_Static_assert(sizeof(struct gflux_return_registration) == 32, "return window ABI");
_Static_assert(sizeof(struct gflux_timer_state) == 64, "timer ABI");
_Static_assert(__alignof__(struct gflux_timer_state) == 64, "timer alignment");

int main(void)
{
	return 0;
}
