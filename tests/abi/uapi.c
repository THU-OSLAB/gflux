// SPDX-License-Identifier: GPL-2.0
/* Also compile with -DGFLUX_INSTALLED_UAPI against the exported headers. */
#ifdef GFLUX_INSTALLED_UAPI
#include <kernel/gflux/abi.h>
#include <kernel/gflux/boot.h>
#include <kernel/gflux/context.h>
#include <kernel/gflux/path_stats.h>
#include <kernel/gflux/return.h>
#include <kernel/gflux/timer.h>
#else
#include <uapi/gflux/abi.h>
#include <uapi/gflux/boot.h>
#include <uapi/gflux/context.h>
#include <uapi/gflux/path_stats.h>
#include <uapi/gflux/return.h>
#include <uapi/gflux/timer.h>
#endif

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
_Static_assert(GFLUX_R0_SYSCALL_PRINT == 1 &&
	GFLUX_R0_SYSCALL_PATH_COUNTERS == 19 &&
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
