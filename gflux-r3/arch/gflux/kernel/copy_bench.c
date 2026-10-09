// SPDX-License-Identifier: GPL-2.0
/* Optional scratch-buffer timing in App-syscall and kernel-thread contexts.
 * Timing excludes buffer preparation, validation, worker RPC and proc I/O.
 */
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <asm/cpufeature.h>
#include <asm/fpu.h>
#include <asm/irqflags.h>
#include <asm/platform.h>
#include <uapi/gflux/copy_bench.h>

#define COPY_BATCH 32
#define COPY_STRIDE 2048
#define COPY_ARENA (COPY_BATCH * COPY_STRIDE)
extern void *gflux_copy_scalar(void *, const void *, size_t);
extern void *gflux_copy_sse(void *, const void *, size_t);
extern void *gflux_copy_avx(void *, const void *, size_t);

struct copy_workspace {
	struct mutex lock;
	void *allocation;
	u8 *src, *dst;
	struct gflux_copy_bench request;
};

static u64 copy_clock(void)
{
	u32 low, high;
	asm volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) :: "memory");
	return ((u64)high << 32) | low;
}

static long run_copy(void *data)
{
	struct copy_workspace *work = data;
	struct gflux_copy_bench *r = &work->request;
	void *(*copy)(void *, const void *, size_t);
	unsigned long flags;
	u64 start, ready, end;
	unsigned int i, j;
	bool simd = r->method >= GFLUX_COPY_SSE;

	switch (r->method) {
	case GFLUX_COPY_REP: copy = memcpy; break;
	case GFLUX_COPY_SCALAR: copy = gflux_copy_scalar; break;
	case GFLUX_COPY_SSE: copy = gflux_copy_sse; break;
	case GFLUX_COPY_AVX: copy = gflux_copy_avx; break;
	default: return -EINVAL;
	}
	preempt_disable();
	r->r3cpu = raw_smp_processor_id();
	if (r->cold) {
		for (i = 0; i < r->batch; i++) {
			for (j = 0; j < r->length + r->offset; j += 64) {
				asm volatile("clflush (%0); clflush (%1)" ::
					"r"(work->src + i * COPY_STRIDE + j),
					"r"(work->dst + i * COPY_STRIDE + j) : "memory");
			}
		}
		asm volatile("mfence" ::: "memory");
	}
	local_irq_save(flags);
	r->fpu_save = simd && test_thread_flag(TIF_USER) &&
		!test_thread_flag(TIF_NEED_FPU_LOAD);
	start = copy_clock();
	if (simd)
		kernel_fpu_begin();
	ready = copy_clock();
	for (i = 0; i < r->batch; i++)
		copy(work->dst + i * COPY_STRIDE + r->offset,
		     work->src + i * COPY_STRIDE + r->offset, r->length);
	if (simd)
		kernel_fpu_end();
	end = copy_clock();
	local_irq_restore(flags);
	preempt_enable();
	r->cycles = end - start;
	r->guard_cycles = ready - start;
	r->tsc_hz = gflux_tsc_hz;
	/* Validate every byte after timing; first/last sentinels catch over-copy. */
	for (i = 0; i < r->batch; i++) {
		u8 *src = work->src + i * COPY_STRIDE + r->offset;
		u8 *dst = work->dst + i * COPY_STRIDE + r->offset;
		if (memcmp(src, dst, r->length) || dst[-1] != 0xa5 || dst[r->length] != 0xa5)
			return -EIO;
	}
	return 0;
}

static int copy_open(struct inode *inode, struct file *file)
{
	struct copy_workspace *work = kzalloc(sizeof(*work), GFP_KERNEL);
	unsigned int i;

	if (!work)
		return -ENOMEM;
	work->allocation = kvzalloc(2 * COPY_ARENA + 256, GFP_KERNEL);
	if (!work->allocation) {
		kfree(work);
		return -ENOMEM;
	}
	work->src = PTR_ALIGN((u8 *)work->allocation, 64) + 64;
	work->dst = work->src + COPY_ARENA;
	for (i = 0; i < COPY_ARENA; i++)
		work->src[i] = (i * 7 + 3) & 255;
	mutex_init(&work->lock);
	file->private_data = work;
	return 0;
}

static long copy_ioctl(struct file *file, unsigned int command, unsigned long argument)
{
	struct copy_workspace *work = file->private_data;
	struct gflux_copy_bench *r = &work->request;
	long result;
	unsigned int i, cpu;

	if (command != GFLUX_COPY_BENCH)
		return -ENOTTY;
	mutex_lock(&work->lock);
	result = -EFAULT;
	if (copy_from_user(r, (void __user *)argument, sizeof(*r)))
		goto out;
	result = -EINVAL;
	if (r->method > GFLUX_COPY_AVX || !r->batch || r->batch > COPY_BATCH ||
	    r->length > 1536 || r->offset > 63 || r->cold > 1 || r->context > GFLUX_COPY_KTHREAD)
		goto out;
	result = -EOPNOTSUPP;
	if (r->method == GFLUX_COPY_AVX && !boot_cpu_has(X86_FEATURE_AVX))
		goto out;
	if (r->cold && !boot_cpu_has(X86_FEATURE_CLFLUSH))
		goto out;
	for (i = 0; i < r->batch; i++)
		memset(work->dst + i * COPY_STRIDE - 1, 0xa5, COPY_STRIDE + 1);
	cpu = get_cpu();
	put_cpu();
	result = r->context == GFLUX_COPY_KTHREAD ? work_on_cpu(cpu, run_copy, work) : run_copy(work);
	if (!result && copy_to_user((void __user *)argument, r, sizeof(*r)))
		result = -EFAULT;
out:
	mutex_unlock(&work->lock);
	return result;
}

static int copy_release(struct inode *inode, struct file *file)
{
	struct copy_workspace *work = file->private_data;

	kvfree(work->allocation);
	kfree(work);
	return 0;
}

static const struct proc_ops copy_ops = {
	.proc_open = copy_open,
	.proc_ioctl = copy_ioctl,
	.proc_release = copy_release,
};
static int __init copy_bench_init(void)
{
	return proc_create("gflux_copy_bench", 0400, NULL, &copy_ops) ? 0 : -ENOMEM;
}
device_initcall(copy_bench_init);
