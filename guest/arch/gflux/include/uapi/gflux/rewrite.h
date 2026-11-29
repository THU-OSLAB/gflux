#ifndef _UAPI_ASM_GFLUX_REWRITE_H
#define _UAPI_ASM_GFLUX_REWRITE_H

/* Marks the synthetic return address pushed by a rewritten two-byte syscall. */
#define GFLUX_REWRITTEN_SYSCALL_TAG (1ULL << 63)

#endif /* _UAPI_ASM_GFLUX_REWRITE_H */
