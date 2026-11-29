#ifndef _FLUX_SIGNAL_ABI_H
#define _FLUX_SIGNAL_ABI_H

#ifdef __KERNEL__
#include <linux/types.h>
#define FLUX_ABI_U64 __u64
#define FLUX_ABI_S32 __s32
#define FLUX_ABI_U32 __u32
#else
#include <stdint.h>
#define FLUX_ABI_U64 uint64_t
#define FLUX_ABI_S32 int32_t
#define FLUX_ABI_U32 uint32_t
#endif

#define FLUX_SIGNAL_ENTRY_COOKIE_TAG 0x465855494e540000ULL
#define FLUX_SIGNAL_ENTRY_COOKIE_TAG_MASK 0xffffffffffff0000ULL
#define FLUX_SIGNAL_ENTRY_COOKIE_VALID (1ULL << 15)
#define FLUX_SIGNAL_ENTRY_COOKIE_UIF (1ULL << 14)
#define FLUX_SIGNAL_ENTRY_COOKIE_CPU_MASK ((1ULL << 14) - 1)

#define FLUX_SIGNAL_STACK_SLOTS 64

#undef FLUX_ABI_U64
#undef FLUX_ABI_S32
#undef FLUX_ABI_U32

#endif /* _FLUX_SIGNAL_ABI_H */
