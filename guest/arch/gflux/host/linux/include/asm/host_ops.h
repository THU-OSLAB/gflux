#ifndef _ASM_GFLUX_HOST_OPS_H
#define _ASM_GFLUX_HOST_OPS_H

#include <gflux/linux/host_ops.h>
#include <linux/thread_info.h>

extern struct gflux_host_operations *gflux_ops;
extern unsigned long *gflux_host_fsbases;

#define GFLUX_CLONE_FLAGS                                                    \
	(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_THREAD | CLONE_SIGHAND | \
	 SIGCHLD)

#include <asm/current.h>
#include <asm/processor.h>
#include <asm/smp.h>

#define __GFLUX_MAP0(m, ...)
#define __GFLUX_MAP1(m, t, a) m(t, a)
#define __GFLUX_MAP2(m, t, a, ...) m(t, a), __GFLUX_MAP1(m, __VA_ARGS__)
#define __GFLUX_MAP3(m, t, a, ...) m(t, a), __GFLUX_MAP2(m, __VA_ARGS__)
#define __GFLUX_MAP4(m, t, a, ...) m(t, a), __GFLUX_MAP3(m, __VA_ARGS__)
#define __GFLUX_MAP5(m, t, a, ...) m(t, a), __GFLUX_MAP4(m, __VA_ARGS__)
#define __GFLUX_MAP6(m, t, a, ...) m(t, a), __GFLUX_MAP5(m, __VA_ARGS__)
#define __GFLUX_MAP7(m, t, a, ...) m(t, a), __GFLUX_MAP6(m, __VA_ARGS__)
#define __GFLUX_MAP8(m, t, a, ...) m(t, a), __GFLUX_MAP7(m, __VA_ARGS__)
#define __GFLUX_MAP9(m, t, a, ...) m(t, a), __GFLUX_MAP8(m, __VA_ARGS__)
#define __GFLUX_MAP(n, ...) __GFLUX_MAP##n(__VA_ARGS__)

#define __GFLUX_SC_DECL(t, a) t a
#define __GFLUX_SC_ARGS(t, a) a

#include <asm/host_tls.h>

#define GFLUX_HOST_CALL_VOID0(__ops, __fn)                          \
	static __always_inline void __ops##_##__fn(void)           \
	{                                                          \
		GFLUX_HOST_CALL_BEGIN(__flags, __fsbase);           \
		__ops->__fn();                                     \
		GFLUX_HOST_CALL_END(__flags, __fsbase);             \
	}

#define GFLUX_HOST_CALL_VOIDx(x, __ops, __fn, ...)                        \
	static __always_inline void __ops##_##__fn(                      \
		__GFLUX_MAP(x, __GFLUX_SC_DECL, __VA_ARGS__))              \
	{                                                                \
		GFLUX_HOST_CALL_BEGIN(__flags, __fsbase);                 \
		__ops->__fn(__GFLUX_MAP(x, __GFLUX_SC_ARGS, __VA_ARGS__)); \
		GFLUX_HOST_CALL_END(__flags, __fsbase);                   \
	}

#define GFLUX_HOST_CALL0(__ops, __fn, __rettype)                     \
	static __always_inline __rettype __ops##_##__fn(void)       \
	{                                                           \
		__rettype __ret;                                    \
		GFLUX_HOST_CALL_BEGIN(__flags, __fsbase);            \
		__ret = __ops->__fn();                              \
		GFLUX_HOST_CALL_END(__flags, __fsbase);              \
		return __ret;                                       \
	}

#define GFLUX_HOST_CALLx(x, __ops, __fn, __rettype, ...)              \
	static __always_inline __rettype __ops##_##__fn(             \
		__GFLUX_MAP(x, __GFLUX_SC_DECL, __VA_ARGS__))          \
	{                                                            \
		__rettype __ret;                                     \
		GFLUX_HOST_CALL_BEGIN(__flags, __fsbase);             \
		__ret = __ops->__fn(                                 \
			__GFLUX_MAP(x, __GFLUX_SC_ARGS, __VA_ARGS__)); \
		GFLUX_HOST_CALL_END(__flags, __fsbase);               \
		return __ret;                                        \
	}

GFLUX_HOST_CALL_VOIDx(2, gflux_ops, print, const char *, str, int, len);
GFLUX_HOST_CALL_VOID0(gflux_ops, panic);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, thread_longjmp, int, cpu);
GFLUX_HOST_CALLx(1, gflux_ops, mem_alloc, void *, unsigned long, size);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, mem_free, void *, addr);
GFLUX_HOST_CALLx(4, gflux_ops, page_alloc, void *, void *, hint, unsigned long,
		size, unsigned long, align, int, flags);
GFLUX_HOST_CALLx(1, gflux_ops, timer_alloc, void *, struct gflux_timer_args *,
		args);
GFLUX_HOST_CALLx(2, gflux_ops, timer_set_oneshot, int, void *, timer,
		unsigned long, delta);

#endif
