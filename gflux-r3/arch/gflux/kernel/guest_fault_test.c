// SPDX-License-Identifier: GPL-2.0
/* Uses real Linux VMAs, folios, kernel threads and exception-table fixups.
 * This is not a replacement application or an application boot-success flag.
 */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/init.h>
#include <linux/kthread.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/shmem_fs.h>
#include <linux/uaccess.h>
#include <linux/syscalls.h>
#include <asm/guest_context.h>
#include <asm/guest_mm.h>
#include <asm/guest_rewrite.h>
#include <asm/syscalls.h>
#include <asm/x86/fpu.h>
#include <uapi/asm/gflux_boot.h>

#define TEST_FILE_ADDRESS ((1UL << 30) + (8UL << 20))
#define TEST_ANON_ADDRESS (TEST_FILE_ADDRESS + PMD_SIZE)
#define TEST_BAD_ADDRESS (TEST_ANON_ADDRESS + PMD_SIZE)
#define TEST_FILE_VALUE 0x123456789abcdef0ULL
#define TEST_MAIN_TAG 0x13579bdf2468ace0ULL
#define TEST_WORKER_TAG 0xfedcba9876543210ULL
#define TEST_FSBASE 0x300000006000UL
#define TEST_FLAGS 0x441UL
#define TEST_READ_MXCSR 0x5f80
#define TEST_WRITE_MXCSR 0x3f80

struct probe_result {
	u64 value, fsbase, xmm, mxcsr, flags, bad_gprs;
};
static_assert(sizeof(struct probe_result) == 48);
extern void gflux_guest_fault_probe(unsigned long address,
				   struct probe_result *result, u64 tag, int write);

struct fault_test {
	struct mm_struct *mm;
	struct folio *folio;
	struct task_struct *reader;
	struct completion armed, done;
	bool reader_blocked;
	struct probe_result worker_result;
};

struct reader_control {
	struct completion start, done;
};

struct rewrite_test {
	struct mm_struct *mm;
	struct completion armed, done;
	bool copy_blocked, gup_blocked, inflight_done;
};

static int guest_rewrite_inflight_copy(void *argument)
{
	struct rewrite_test *test = argument;
	struct gflux_uaccess_guard guard;
	u64 value = TEST_MAIN_TAG;

	kthread_use_mm(test->mm);
	BUG_ON(!gflux_guest_uaccess_begin((void __user *)TEST_ANON_ADDRESS,
					 sizeof(value), &guard));
	complete(&test->armed);
	msleep(20);
	/* Model a copy preempted after admission but before the actual store. */
	BUG_ON(copy_user_generic((void *)TEST_ANON_ADDRESS, &value, sizeof(value)));
	WRITE_ONCE(test->inflight_done, true);
	gflux_guest_uaccess_end(&guard);
	kthread_unuse_mm(test->mm);
	mmput(test->mm);
	complete(&test->done);
	return 0;
}

static int guest_rewrite_competitor(void *argument)
{
	struct rewrite_test *test = argument;
	u64 __user *address = (u64 __user *)TEST_ANON_ADDRESS;

	kthread_use_mm(test->mm);
	/* This kthread has no syscall uaccess-depth scope: it must still obey
	 * the published transaction, including its software-PTE GUP path.
	 */
	test->copy_blocked = put_user(TEST_WORKER_TAG, address) == -EFAULT;
	test->copy_blocked &= clear_user(address, sizeof(*address)) == sizeof(*address);
	{
		u64 value = TEST_WORKER_TAG;

		test->copy_blocked &= gflux_guest_rewrite_copy_to_user(address,
					&value, sizeof(value)) == sizeof(value);
	}
	test->gup_blocked = get_user_pages_unlocked(TEST_ANON_ADDRESS, 1, NULL,
						  FOLL_WRITE) == -EFAULT;
	kthread_unuse_mm(test->mm);
	mmput(test->mm);
	complete(&test->done);
	return 0;
}

static void guest_rewrite_transaction_test(struct mm_struct *mm)
{
	struct rewrite_test test = { .mm = mm };
	struct gflux_rewrite_pages hold;
	struct task_struct *worker;
	struct page *external;
	u64 value = TEST_MAIN_TAG;

	BUG_ON(put_user(value, (u64 __user *)TEST_ANON_ADDRESS));
	/* Kernel stack and static-image bytes are not application uaccess. */
	BUG_ON(put_user(0, (u64 __user *)&value) != -EFAULT);
	BUG_ON(value != TEST_MAIN_TAG);
	BUG_ON(gflux_mpk_uaccess_range_ok((void __user *)((64UL << 20) - 1), 2));
	mutex_lock(&mm->context.host_rewrite_mutex);
	init_completion(&test.armed);
	init_completion(&test.done);
	mmget(mm);
	worker = kthread_create(guest_rewrite_inflight_copy, &test, "gflux-old-copy");
	BUG_ON(IS_ERR(worker));
	get_task_struct(worker);
	wake_up_process(worker);
	wait_for_completion(&test.armed);
	gflux_rewrite_range_publish(TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE);
	BUG_ON(!READ_ONCE(test.inflight_done));
	wait_for_completion(&test.done);
	kthread_stop(worker);
	put_task_struct(worker);
	BUG_ON(get_user_pages_unlocked(TEST_ANON_ADDRESS, 1, &external, FOLL_WRITE) != 1);
	BUG_ON(gflux_guest_rewrite_pin(TEST_ANON_ADDRESS, PAGE_SIZE, &hold) != -EBUSY);
	put_page(external);
	BUG_ON(gflux_guest_rewrite_pin(TEST_ANON_ADDRESS, PAGE_SIZE, &hold));
	BUG_ON(gflux_guest_mm_rewrite_begin(mm, TEST_ANON_ADDRESS, PAGE_SIZE));
	BUG_ON(get_user_pages_unlocked(TEST_ANON_ADDRESS, 1, NULL, FOLL_WRITE) != 1);
	reinit_completion(&test.done);
	mmget(mm);
	worker = kthread_create(guest_rewrite_competitor, &test, "gflux-rewrite-test");
	BUG_ON(IS_ERR(worker));
	get_task_struct(worker);
	wake_up_process(worker);
	wait_for_completion(&test.done);
	kthread_stop(worker);
	put_task_struct(worker);
	BUG_ON(!test.copy_blocked || !test.gup_blocked);
	/* A generic callback in the owner's task is not an internal rewrite copy. */
	BUG_ON(get_user(value, (u64 __user *)TEST_ANON_ADDRESS) != -EFAULT);
	BUG_ON(gflux_guest_rewrite_copy_from_user(&value,
				 (void __user *)TEST_ANON_ADDRESS, sizeof(value)));
	BUG_ON(value != TEST_MAIN_TAG);
	BUG_ON(sys_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_EXEC));
	BUG_ON(gflux_guest_mm_rewrite_end(mm, TEST_ANON_ADDRESS, PAGE_SIZE));
	gflux_guest_rewrite_unpin(&hold);
	gflux_rewrite_range_publish(0, 0);
	mutex_unlock(&mm->context.host_rewrite_mutex);
	BUG_ON(get_user_pages_unlocked(TEST_ANON_ADDRESS, 1, NULL,
				      FOLL_WRITE | FOLL_FORCE) != -EFAULT);
	BUG_ON(sys_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_WRITE));
	pr_info("gflux rewrite transaction test passed: owner_copy=1 competing_copy=1 competing_gup=1 forced_rx_gup=1 kernel_uaccess=1 inflight_copy=1 outstanding_refs=1 owner_scope=1\n");
#ifdef CONFIG_GFLUX_MPK
	{
		/* Overlong nonzero instruction: rejected by the current stub or by
		 * a future real decoder, never certified as executable application code.
		 */
		u8 bad[16] = { [0 ... 14] = 0x66, [15] = 0x90 };
		long error;

		BUG_ON(copy_to_user((void __user *)TEST_ANON_ADDRESS, bad, sizeof(bad)));
		error = sys_gflux_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_EXEC);
		BUG_ON(error != -EOPNOTSUPP && error != -ENOEXEC);
		mutex_lock(&mm->context.host_rewrite_mutex);
		gflux_rewrite_range_publish(TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE);
		/* A leaked prior transaction would make BEGIN return EBUSY. */
		BUG_ON(gflux_guest_mm_rewrite_begin(mm, TEST_ANON_ADDRESS, PAGE_SIZE));
		BUG_ON(gflux_guest_mm_rewrite_end(mm, TEST_ANON_ADDRESS, PAGE_SIZE));
		gflux_rewrite_range_publish(0, 0);
		mutex_unlock(&mm->context.host_rewrite_mutex);
		BUG_ON(sys_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_WRITE));
		pr_info("gflux MPK failed-rewrite cleanup passed: transaction_reusable=1\n");
	}
#endif
}

static void guest_gs_service_test(void)
{
	unsigned long original, after, flags;
	long result = GFLUX_SERVICE_SET_GSBASE;

	local_irq_save(flags);
	asm volatile("rdgsbase %0" : "=r"(original));
	asm volatile("int %2" : "+a"(result) : "D"(~0UL),
		     "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	asm volatile("rdgsbase %0" : "=r"(after));
	BUG_ON(result != -EINVAL || original != after);
	wrgsbase(original);
	asm volatile("rdgsbase %0" : "=r"(after));
	BUG_ON(original != after);
	local_irq_restore(flags);
	pr_info("gflux GS service test passed: restore=1 rejected_base_unchanged=1\n");
}

static bool probe_valid(const struct probe_result *result, u64 value, u64 tag,
			unsigned int mxcsr)
{
	return result->value == value && result->fsbase == TEST_FSBASE &&
		result->xmm == tag && result->mxcsr == mxcsr && !result->bad_gprs &&
		(result->flags & TEST_FLAGS) == TEST_FLAGS;
}

static int fault_unlock_worker(void *argument)
{
	struct fault_test *test = argument;
	unsigned int mxcsr = MXCSR_DEFAULT;

	wait_for_completion(&test->armed);
	msleep(20);
	test->reader_blocked = !!READ_ONCE(test->reader->__state);
	kthread_use_mm(test->mm);
	/* A second fault must work while the first task sleeps in file fault. */
	gflux_guest_fault_probe(TEST_ANON_ADDRESS, &test->worker_result,
				TEST_WORKER_TAG, 1);
	kthread_unuse_mm(test->mm);
	/* Leave different SIMD/control state behind: restoring the first task
	 * cannot accidentally pass merely because the worker preserved it.
	 */
	asm volatile("pxor %%xmm0, %%xmm0; ldmxcsr %0" : : "m"(mxcsr) : "memory");
	folio_unlock(test->folio);
	mmput(test->mm);
	complete(&test->done);
	return 0;
}

static int guest_fault_reader(void *argument)
{
	struct reader_control *control = argument;
	struct fault_test test = { .reader = current };
	struct probe_result result = { };
	struct gflux_uaccess_guard guard;
	struct task_struct *worker;
	struct file *file;
	struct rlimit stack_limit = current->signal->rlim[RLIMIT_STACK];
	loff_t position = 0;
	u64 value = TEST_FILE_VALUE, faults = gflux_guest_fault_count();
	unsigned long address, irq_flags;
	long result_code;

	wait_for_completion(&control->start);
	guest_gs_service_test();
	file = shmem_file_setup("gflux-fault-test", PAGE_SIZE, VM_NORESERVE);
	BUG_ON(IS_ERR(file));
	BUG_ON(kernel_write(file, &value, sizeof(value), &position) != sizeof(value));
	test.folio = filemap_get_folio(file->f_mapping, 0);
	BUG_ON(IS_ERR(test.folio));
	test.mm = mm_alloc();
	BUG_ON(!test.mm);
	arch_pick_mmap_layout(test.mm, &stack_limit);
	kthread_use_mm(test.mm);
	address = vm_mmap(file, TEST_FILE_ADDRESS, PAGE_SIZE, PROT_READ,
			  MAP_PRIVATE | MAP_FIXED_NOREPLACE, 0);
	BUG_ON(address != TEST_FILE_ADDRESS);
	address = vm_mmap(NULL, TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, 0);
	BUG_ON(address != TEST_ANON_ADDRESS);
	/* Like exec's allocator, test against an initialized, nonempty VMA tree. */
	gflux_guest_layout_selftest(test.mm);
	guest_rewrite_transaction_test(test.mm);

	init_completion(&test.armed);
	init_completion(&test.done);
	folio_lock(test.folio);
	mmget(test.mm);
	worker = kthread_run(fault_unlock_worker, &test, "gflux-fault-test");
	BUG_ON(IS_ERR(worker));
	/* Worker cannot exit until we arm it, so pin its task before that point. */
	get_task_struct(worker);
	complete(&test.armed);
	BUG_ON(!gflux_guest_uaccess_begin((void __user *)TEST_FILE_ADDRESS,
					 sizeof(value), &guard));
	gflux_guest_fault_probe(TEST_FILE_ADDRESS, &result, TEST_MAIN_TAG, 0);
	gflux_guest_uaccess_end(&guard);
	wait_for_completion(&test.done);
	kthread_stop(worker);
	put_task_struct(worker);
	BUG_ON(!test.reader_blocked);
	BUG_ON(!probe_valid(&result, TEST_FILE_VALUE, TEST_MAIN_TAG, TEST_READ_MXCSR));
	BUG_ON(!probe_valid(&test.worker_result, TEST_WORKER_TAG, TEST_WORKER_TAG, TEST_WRITE_MXCSR));

	/* An already-present Linux PTE also needs repair after explicit revoke. */
	BUG_ON(gflux_guest_mm_invalidate(test.mm, TEST_FILE_ADDRESS, TEST_FILE_ADDRESS + PAGE_SIZE));
	memset(&result, 0, sizeof(result));
	gflux_guest_fault_probe(TEST_FILE_ADDRESS, &result, TEST_MAIN_TAG, 0);
	BUG_ON(!probe_valid(&result, TEST_FILE_VALUE, TEST_MAIN_TAG, TEST_READ_MXCSR));

	/* IRQ-off kernel uaccess must use the exception table, never sleep or
	 * accidentally enable software IRQ delivery on its return.
	 */
	local_irq_save(irq_flags);
	result_code = get_user(value, (u64 __user *)TEST_BAD_ADDRESS);
	BUG_ON(result_code != -EFAULT || !irqs_disabled());
	local_irq_restore(irq_flags);
	BUG_ON(vm_munmap(TEST_FILE_ADDRESS, PAGE_SIZE));
	BUG_ON(vm_munmap(TEST_ANON_ADDRESS, PAGE_SIZE));
	kthread_unuse_mm(test.mm);
	mmput(test.mm);
	folio_put(test.folio);
	fput(file);
	faults = gflux_guest_fault_count() - faults;
	BUG_ON(faults < 4);
	pr_info("gflux direct fault test passed: file_wait=1 task_switch=1 regs_fs_simd=1 alias_repair=1 irqoff_fixup=1 faults=%llu\n",
		faults);
	complete(&control->done);
	return 0;
}

static int __init guest_fault_selftest(void)
{
	struct reader_control control;
	struct task_struct *reader;

	/* Linux starts init through user_mode_thread(), not PF_KTHREAD. Use a
	 * real kthread so use_mm/unuse_mm retain their normal lifecycle contract.
	 */
	init_completion(&control.start);
	init_completion(&control.done);
	reader = kthread_run(guest_fault_reader, &control, "gflux-fault-reader");
	BUG_ON(IS_ERR(reader));
	get_task_struct(reader);
	complete(&control.start);
	wait_for_completion(&control.done);
	kthread_stop(reader);
	put_task_struct(reader);
	return 0;
}
late_initcall(guest_fault_selftest);
