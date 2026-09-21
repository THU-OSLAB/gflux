#ifndef _ASM_GFLUX_HOST_OPS_H
#define _ASM_GFLUX_HOST_OPS_H

#include <uapi/asm/host_ops.h>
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

static inline u64 gflux_host_fsbase(void)
{
#ifdef CONFIG_SMP
	return gflux_host_fsbases[raw_smp_processor_id()];
#else
	return gflux_host_fsbases[0];
#endif
}

static inline u64 gflux_host_call_save_fsbase(void)
{
	unsigned long fsbase;

	asm volatile("rdfsbase %0" : "=r"(fsbase));

	return fsbase;
}

static inline void gflux_host_call_restore_fsbase(u64 fsbase)
{
	asm volatile("wrfsbase %0" : : "r"(fsbase));
}


#define GFLUX_HOST_CALL_BEGIN(__flags, __fsbase)            \
	u64 __fsbase = gflux_host_call_save_fsbase();       \
	gflux_host_call_restore_fsbase(gflux_host_fsbase())

#define GFLUX_HOST_CALL_END(__flags, __fsbase) \
	gflux_host_call_restore_fsbase(__fsbase)

#define GFLUX_HOST_CALL_VOID0(__ops, __fn)                          \
	static __always_inline void __ops##_##__fn(void)           \
	{                                                          \
		GFLUX_HOST_CALL_BEGIN(__flags, __fsbase);           \
		__ops->__fn();                                     \
		GFLUX_HOST_CALL_END(__flags, __fsbase);             \
	}                                                          \
	static __always_inline void __ops##_##__fn##_raw(void)     \
	{                                                          \
		__ops->__fn();                                     \
	}

#define GFLUX_HOST_CALL_VOIDx(x, __ops, __fn, ...)                        \
	static __always_inline void __ops##_##__fn(                      \
		__GFLUX_MAP(x, __GFLUX_SC_DECL, __VA_ARGS__))              \
	{                                                                \
		GFLUX_HOST_CALL_BEGIN(__flags, __fsbase);                 \
		__ops->__fn(__GFLUX_MAP(x, __GFLUX_SC_ARGS, __VA_ARGS__)); \
		GFLUX_HOST_CALL_END(__flags, __fsbase);                   \
	}                                                                \
	static __always_inline void __ops##_##__fn##_raw(                \
		__GFLUX_MAP(x, __GFLUX_SC_DECL, __VA_ARGS__))              \
	{                                                                \
		__ops->__fn(__GFLUX_MAP(x, __GFLUX_SC_ARGS, __VA_ARGS__)); \
	}

#define GFLUX_HOST_CALL0(__ops, __fn, __rettype)                     \
	static __always_inline __rettype __ops##_##__fn(void)       \
	{                                                           \
		__rettype __ret;                                    \
		GFLUX_HOST_CALL_BEGIN(__flags, __fsbase);            \
		__ret = __ops->__fn();                              \
		GFLUX_HOST_CALL_END(__flags, __fsbase);              \
		return __ret;                                       \
	}                                                           \
	static __always_inline __rettype __ops##_##__fn##_raw(void) \
	{                                                           \
		return __ops->__fn();                               \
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
	}                                                            \
	static __always_inline __rettype __ops##_##__fn##_raw(       \
		__GFLUX_MAP(x, __GFLUX_SC_DECL, __VA_ARGS__))          \
	{                                                            \
		return __ops->__fn(                                  \
			__GFLUX_MAP(x, __GFLUX_SC_ARGS, __VA_ARGS__)); \
	}


typedef void (*gflux_thread_fn_t)(void *);

GFLUX_HOST_CALL_VOIDx(2, gflux_ops, print, const char *, str, int, len);
GFLUX_HOST_CALL_VOID0(gflux_ops, panic);
GFLUX_HOST_CALLx(1, gflux_ops, sem_alloc, struct gflux_sem *, int, count);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, sem_free, struct gflux_sem *, sem);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, sem_up, struct gflux_sem *, sem);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, sem_down, struct gflux_sem *, sem);
GFLUX_HOST_CALLx(1, gflux_ops, mutex_alloc, struct gflux_mutex *, int, recursive);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, mutex_free, struct gflux_mutex *, mutex);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, mutex_lock, struct gflux_mutex *, mutex);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, mutex_unlock, struct gflux_mutex *, mutex);
GFLUX_HOST_CALLx(3, gflux_ops, thread_create, gflux_thread_t, gflux_thread_fn_t, f,
		void *, arg, char *, name);
GFLUX_HOST_CALL_VOID0(gflux_ops, thread_detach);
GFLUX_HOST_CALL_VOID0(gflux_ops, thread_exit);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, thread_longjmp, int, cpu);
GFLUX_HOST_CALLx(1, gflux_ops, thread_join, int, gflux_thread_t, tid);
GFLUX_HOST_CALL0(gflux_ops, thread_self, gflux_thread_t);
GFLUX_HOST_CALLx(2, gflux_ops, thread_equal, int, gflux_thread_t, a, gflux_thread_t,
		b);
GFLUX_HOST_CALLx(1, gflux_ops, thread_stack, void *, unsigned long *, size);
GFLUX_HOST_CALLx(1, gflux_ops, thread_bind, int, int, cpu);
GFLUX_HOST_CALLx(1, gflux_ops, mem_alloc, void *, unsigned long, size);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, mem_free, void *, addr);
GFLUX_HOST_CALLx(4, gflux_ops, page_alloc, void *, void *, hint, unsigned long,
		size, unsigned long, align, int, flags);
GFLUX_HOST_CALL_VOIDx(2, gflux_ops, page_free, void *, addr, unsigned long, size);
GFLUX_HOST_CALLx(1, gflux_ops, page_handle, int, void *, addr);
GFLUX_HOST_CALLx(1, gflux_ops, va_to_pa, void *, void *, addr);
GFLUX_HOST_CALL0(gflux_ops, time, unsigned long long);
GFLUX_HOST_CALLx(1, gflux_ops, timer_alloc, void *, struct gflux_timer_args *,
		args);
GFLUX_HOST_CALLx(2, gflux_ops, timer_set_oneshot, int, void *, timer,
		unsigned long, delta);
GFLUX_HOST_CALL_VOIDx(1, gflux_ops, timer_free, void *, timer);
GFLUX_HOST_CALLx(2, gflux_ops, ioremap, void *, long, addr, int, size);
GFLUX_HOST_CALLx(4, gflux_ops, iomem_access, int, const volatile void *, addr,
		void *, val, int, size, int, write);
GFLUX_HOST_CALL0(gflux_ops, gettid, long);
GFLUX_HOST_CALL0(gflux_ops, getcpu, int);
GFLUX_HOST_CALL_VOID0(gflux_ops, yield);
GFLUX_HOST_CALLx(2, gflux_ops, uintr_register_ipi, int, int, cpu, int, vector);
GFLUX_HOST_CALLx(3, gflux_ops, handle_mpk_fault, int, int, sig, void *, ucontext,
		struct gflux_mpk_cmp64 *, cmp);
GFLUX_HOST_CALLx(2, gflux_ops, rewrite_exec, int, void *, addr, unsigned long,
		len);
GFLUX_HOST_CALLx(3, gflux_ops, invalidate_exec, int, void *, addr,
		unsigned long, len, bool, restore);

#ifdef CONFIG_GFLUX_SPDK
#include <uapi/asm/spdk.h>

extern struct gflux_spdk *gflux_spdk;
extern struct gflux_spdk_operations *gflux_spdk_ops;

GFLUX_HOST_CALLx(1, gflux_spdk_ops, cpl_is_error, int,
		const struct spdk_nvme_cpl *, cpl);
GFLUX_HOST_CALLx(1, gflux_spdk_ops, ns_get_size, uint64_t, struct spdk_nvme_ns *,
		ns);
GFLUX_HOST_CALLx(1, gflux_spdk_ops, ns_get_sector_size, uint32_t,
		struct spdk_nvme_ns *, ns);
GFLUX_HOST_CALLx(8, gflux_spdk_ops, ns_cmd_write, int, struct spdk_nvme_ns *, ns,
		struct spdk_nvme_qpair *, qpair, void *, payload, uint64_t, lba,
		uint32_t, lba_count, spdk_nvme_cmd_cb, cb_fn, void *, cb_arg,
		uint32_t, io_flags);
GFLUX_HOST_CALLx(9, gflux_spdk_ops, ns_cmd_writev, int, struct spdk_nvme_ns *, ns,
		struct spdk_nvme_qpair *, qpair, uint64_t, lba, uint32_t,
		lba_count, spdk_nvme_cmd_cb, cb_fn, void *, cb_arg, uint32_t,
		io_flags, spdk_nvme_req_reset_sgl_cb, reset_sgl_fn,
		spdk_nvme_req_next_sge_cb, next_sge_fn);
GFLUX_HOST_CALLx(8, gflux_spdk_ops, ns_cmd_read, int, struct spdk_nvme_ns *, ns,
		struct spdk_nvme_qpair *, qpair, void *, payload, uint64_t, lba,
		uint32_t, lba_count, spdk_nvme_cmd_cb, cb_fn, void *, cb_arg,
		uint32_t, io_flags);
GFLUX_HOST_CALLx(9, gflux_spdk_ops, ns_cmd_readv, int, struct spdk_nvme_ns *, ns,
		struct spdk_nvme_qpair *, qpair, uint64_t, lba, uint32_t,
		lba_count, spdk_nvme_cmd_cb, cb_fn, void *, cb_arg, uint32_t,
		io_flags, spdk_nvme_req_reset_sgl_cb, reset_sgl_fn,
		spdk_nvme_req_next_sge_cb, next_sge_fn);
GFLUX_HOST_CALLx(1, gflux_spdk_ops, mempool_get, void *, struct spdk_mempool *,
		mp);
GFLUX_HOST_CALL_VOIDx(2, gflux_spdk_ops, mempool_put, struct spdk_mempool *, mp,
		     void *, buf);
GFLUX_HOST_CALLx(2, gflux_spdk_ops, qpair_process_completions, int,
		struct spdk_nvme_qpair *, qpair, uint32_t, timeout);
#endif

#endif
