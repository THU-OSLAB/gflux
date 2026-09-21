#ifndef _GFLUX_SIGNAL_ABI_H
#define _GFLUX_SIGNAL_ABI_H

#ifdef __KERNEL__
#include <linux/types.h>
#define GFLUX_ABI_U64 __u64
#define GFLUX_ABI_S32 __s32
#define GFLUX_ABI_U32 __u32
#else
#include <stdint.h>
#define GFLUX_ABI_U64 uint64_t
#define GFLUX_ABI_S32 int32_t
#define GFLUX_ABI_U32 uint32_t
#endif

#define GFLUX_SIGNAL_ENTRY_COOKIE_TAG 0x465855494e540000ULL
#define GFLUX_SIGNAL_ENTRY_COOKIE_TAG_MASK 0xffffffffffff0000ULL
#define GFLUX_SIGNAL_ENTRY_COOKIE_VALID (1ULL << 15)
#define GFLUX_SIGNAL_ENTRY_COOKIE_UIF (1ULL << 14)
#define GFLUX_SIGNAL_ENTRY_COOKIE_CPU_MASK ((1ULL << 14) - 1)

#define GFLUX_SIGNAL_STACK_SLOTS 64

struct gflux_uintr_setup {
	GFLUX_ABI_U64 handler;
	GFLUX_ABI_U64 host_fsbase;
	GFLUX_ABI_U64 signal_stack;
	GFLUX_ABI_U64 signal_stack_slot_size;
	GFLUX_ABI_S32 logical_cpu;
	GFLUX_ABI_U32 reserved;
	GFLUX_ABI_U64 synthetic_handler;
};

_Static_assert(sizeof(struct gflux_uintr_setup) == 48, "gflux_uintr_setup size");
_Static_assert(__builtin_offsetof(struct gflux_uintr_setup, handler) == 0, "gflux_uintr_setup handler offset");
_Static_assert(__builtin_offsetof(struct gflux_uintr_setup, host_fsbase) == 8, "gflux_uintr_setup host_fsbase offset");
_Static_assert(__builtin_offsetof(struct gflux_uintr_setup, signal_stack) == 16, "gflux_uintr_setup signal_stack offset");
_Static_assert(__builtin_offsetof(struct gflux_uintr_setup, signal_stack_slot_size) == 24, "gflux_uintr_setup signal_stack_slot_size offset");
_Static_assert(__builtin_offsetof(struct gflux_uintr_setup, logical_cpu) == 32, "gflux_uintr_setup logical_cpu offset");
_Static_assert(__builtin_offsetof(struct gflux_uintr_setup, reserved) == 36, "gflux_uintr_setup reserved offset");

_Static_assert(__builtin_offsetof(struct gflux_uintr_setup, synthetic_handler) == 40, "gflux_uintr_setup synthetic_handler offset");

#undef GFLUX_ABI_U64
#undef GFLUX_ABI_S32
#undef GFLUX_ABI_U32

#endif /* _GFLUX_SIGNAL_ABI_H */
