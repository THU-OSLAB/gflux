// SPDX-License-Identifier: GPL-2.0
/* Uses real Linux VMAs, folios, kernel threads and exception-table fixups.
 * This is not a replacement application or an application boot-success flag.
 */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/init.h>
#include <linux/kthread.h>
#include <linux/kernel_stat.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/shmem_fs.h>
#include <linux/uaccess.h>
#include <linux/syscalls.h>
#include <linux/workqueue.h>
#include <asm/exception.h>
#include <asm/aspace.h>
#include <asm/rewrite.h>
#include <asm/runtime.h>
#include <asm/platform.h>
#include <asm/irq.h>
#include <asm/notify.h>
#include <asm/r0_call.h>
#include <asm/syscalls.h>
#include <asm/fpu.h>
#include <asm/mmu_context.h>
#include <uapi/gflux/ops.h>
#include <uapi/gflux/boot.h>
#include <uapi/gflux/path_stats.h>

#define TEST_FILE_ADDRESS ((1UL << 30) + (8UL << 20))
#define TEST_ANON_ADDRESS (TEST_FILE_ADDRESS + PMD_SIZE)
#define TEST_BAD_ADDRESS (TEST_ANON_ADDRESS + PMD_SIZE)
#define TEST_COPY_ADDRESS (TEST_BAD_ADDRESS + PMD_SIZE)
#define TEST_COPY_PAGES 4
#define TEST_FILE_VALUE 0x123456789abcdef0ULL
#define TEST_MAIN_TAG 0x13579bdf2468ace0ULL
#define TEST_WORKER_TAG 0xfedcba9876543210ULL
#define TEST_FSBASE 0x300000006000UL
#define TEST_FLAGS 0x441UL
#define TEST_READ_MXCSR 0x5f80
#define TEST_WRITE_MXCSR 0x3f80
#define TEST_NOTIFY_ROUNDS 64

static pte_t *test_pte(struct mm_struct *mm, unsigned long address)
{
	pgd_t *pgd = pgd_offset(mm, address);
	p4d_t *p4d = p4d_offset(pgd, address);
	pud_t *pud = pud_offset(p4d, address);
	pmd_t *pmd = pmd_offset(pud, address);

	BUG_ON(!pmd_present(*pmd) || pmd_leaf(*pmd));
	return pte_offset_kernel(pmd, address);
}

static void path_counters(u64 *counters)
{
	BUG_ON(gflux_abi_syscall2(GFLUX_R0_SYSCALL_PATH_COUNTERS,
				 (unsigned long)counters,
				 GFLUX_PATH_COUNTER_COUNT * sizeof(*counters)));
}

static u64 path_ticks(void)
{
	u32 lo, hi;

	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return ((u64)hi << 32) | lo;
}

static void local_fault_path_test(void)
{
	const unsigned int pages = 64;
	unsigned long address = TEST_ANON_ADDRESS + 16 * PMD_SIZE;
	u64 before[GFLUX_PATH_COUNTER_COUNT], after[GFLUX_PATH_COUNTER_COUNT];
	u64 total[GFLUX_PATH_COUNTER_COUNT] = { }, ticks, fast_ticks = 0, slow_ticks = 0;
	unsigned int i, j, fast = 0, slow = 0;

	BUG_ON(vm_mmap(NULL, address, (pages + 1) * PAGE_SIZE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, 0) != address);
	/* Prepare the leaf table; the measured pages themselves stay absent. */
	WRITE_ONCE(*(u64 *)address, 1);
	migrate_disable();
	for (i = 1; i <= pages; i++) {
		path_counters(before);
		ticks = path_ticks();
		WRITE_ONCE(*(u64 *)(address + i * PAGE_SIZE), i);
		ticks = path_ticks() - ticks;
		path_counters(after);
		for (j = 0; j < GFLUX_PATH_COUNTER_COUNT; j++)
			after[j] -= before[j];
		/* Counter gates are outside the timed interval. Scheduling remains
		 * legal: report such samples separately, never hide their gates.
		 */
		BUG_ON(after[GFLUX_PATH_SYSCALLS] < 1);
		after[GFLUX_PATH_SYSCALLS]--;
		/* Hardware fault frames normally carry RF. The local JMP return
		 * cannot restore RF, so report the explicit full-flags R0 return
		 * rather than silently clearing it or pretending this is gate-free.
		 */
		BUG_ON(after[GFLUX_PATH_PAGE_FAULTS] != 1);
		for (j = 0; j < GFLUX_PATH_COUNTER_COUNT; j++)
			total[j] += after[j];
		if (!after[GFLUX_PATH_SYSCALLS] && !after[GFLUX_PATH_NOTIFY_POLLS] &&
		    !after[GFLUX_PATH_NOTIFICATIONS] && !after[GFLUX_PATH_TLB_IPIS] &&
		    !after[GFLUX_PATH_NOTIFY_SENDS] && !after[GFLUX_PATH_NOTIFY_RETURNS]) {
			fast++;
			fast_ticks += ticks;
		} else {
			slow++;
			slow_ticks += ticks;
		}
	}
	migrate_enable();
	BUG_ON(fast + slow != pages || total[GFLUX_PATH_MM_FENCES]);
	pr_info("gflux local PF path passed: pages=%u resume_gate=%llu fence=%llu switch=%llu tlb_ipi=%llu syscalls=%llu timer_syscalls=%llu notify_poll=%llu notifications=%llu notify_sends=%llu notify_returns=%llu fast=%u slow=%u fast_ticks=%llu slow_ticks=%llu\n",
		pages, total[GFLUX_PATH_CONTEXT_RESUME], total[GFLUX_PATH_MM_FENCES],
		total[GFLUX_PATH_MM_SWITCHES], total[GFLUX_PATH_TLB_IPIS],
		total[GFLUX_PATH_SYSCALLS], total[GFLUX_PATH_TIMER_SYSCALLS],
		total[GFLUX_PATH_NOTIFY_POLLS], total[GFLUX_PATH_NOTIFICATIONS],
		total[GFLUX_PATH_NOTIFY_SENDS], total[GFLUX_PATH_NOTIFY_RETURNS],
		fast, slow, fast ? fast_ticks / fast : 0, slow ? slow_ticks / slow : 0);
	BUG_ON(vm_munmap(address, (pages + 1) * PAGE_SIZE));
}

static void native_pte_test(struct mm_struct *mm)
{
	unsigned long old, next, root;
	pte_t *ptep = test_pte(mm, TEST_ANON_ADDRESS);
	pmd_t *kernel_pmd = pmd_off(&init_mm, (unsigned long)mm->pgd);
	spinlock_t *ptl = pte_lockptr(mm, pmd_off(mm, TEST_ANON_ADDRESS));
	u64 value, faults;

	root = gflux_abi_syscall1(GFLUX_R0_SYSCALL_MM_ROOT, mm->context.aspace_handle);
	BUG_ON(root != __pa(mm->pgd));
	BUG_ON(gflux_user_pte_present(mm, 0x0c400000UL));
	/* High-memory allocations use huge direct-map leaves. Check the resolved
	 * page and protection bits without assuming the PGD alias is a PTE.
	 */
	old = pmd_leaf(*kernel_pmd) ? pmd_val(READ_ONCE(*kernel_pmd)) :
		pte_val(READ_ONCE(*test_pte(&init_mm, (unsigned long)mm->pgd)));
	next = old & GFLUX_PFN_MASK;
	if (pmd_leaf(*kernel_pmd))
		next = (next & PMD_MASK) | ((unsigned long)mm->pgd & ~PMD_MASK);
	BUG_ON(next != root || (old & _PAGE_PKEY_MASK) ||
	       !(old & _PAGE_NX));
	spin_lock(ptl);
	old = READ_ONCE(ptep->pte);
	BUG_ON((old & (_PAGE_PRESENT | _PAGE_RW | _PAGE_NX | _PAGE_PKEY_MASK)) !=
	       (_PAGE_PRESENT | _PAGE_RW | _PAGE_NX | _PAGE_APP_KEY));
	BUG_ON(pte_pfn(*ptep) != ((old & GFLUX_PFN_MASK) >> PAGE_SHIFT));
	do {
		next = old & ~(_PAGE_ACCESSED | _PAGE_DIRTY);
	} while (!try_cmpxchg(&ptep->pte, &old, next));
	spin_unlock(ptl);
	BUG_ON(gflux_aspace_invalidate(mm, TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE));
	faults = gflux_fault_count();
	value = READ_ONCE(*(u64 *)TEST_ANON_ADDRESS);
	BUG_ON(!(READ_ONCE(ptep->pte) & _PAGE_ACCESSED));
	BUG_ON(READ_ONCE(ptep->pte) & _PAGE_DIRTY);
	WRITE_ONCE(*(u64 *)TEST_ANON_ADDRESS, value);
	BUG_ON(!(READ_ONCE(ptep->pte) & _PAGE_DIRTY));
	BUG_ON(gflux_fault_count() != faults);
	/* Swap software bits must never collide with PRESENT or PROTNONE. */
	BUG_ON(pte_present(__swp_entry_to_pte(__swp_entry(31, 12345))));
	BUG_ON(__swp_type(__swp_entry(31, 12345)) != 31 ||
	       __swp_offset(__swp_entry(31, 12345)) != 12345);
	BUG_ON(gflux_map_runtime(mm));
	/* The ABI header is readable but cannot be overwritten by App. Inspect
	 * its actual native entry, not just the expected application fault.
	 */
	value = READ_ONCE(*(u64 *)GFLUX_RUNTIME_HEADER_ADDR);
	BUG_ON(!value);
	old = pte_val(READ_ONCE(*test_pte(mm, GFLUX_RUNTIME_HEADER_ADDR)));
	BUG_ON((old & (_PAGE_PKEY_MASK | _PAGE_RW)) != _PAGE_SHARED_KEY);
	pr_info("gflux native PTE test passed: cr3_is_linux_pgd=1 hardware_ad=1 pfn_mask=1 swap=1 no_ad_fault=1 boot_probe_absent=1 shared_key2=1\n");
}

static void native_pcid_test(struct mm_struct *mm)
{
	struct mm_struct *other[9];
	pte_t *ptep = test_pte(mm, TEST_ANON_ADDRESS);
	pte_t saved = READ_ONCE(*ptep);
	u64 before[GFLUX_PATH_COUNTER_COUNT], after[GFLUX_PATH_COUNTER_COUNT];
	u64 original = READ_ONCE(*(u64 *)TEST_ANON_ADDRESS), ticks;
	u64 stale_before[GFLUX_PATH_COUNTER_COUNT], stale_after[GFLUX_PATH_COUNTER_COUNT];
	unsigned long flags, replacement;
	u32 eax = 1, ebx, ecx, edx;
	unsigned int i;

	asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
	for (i = 0; i < ARRAY_SIZE(other); i++) {
		other[i] = mm_alloc();
		BUG_ON(!other[i]);
	}
	/* These roots share protected kernel mappings. During this bounded,
	 * IRQ-off test there is no application execution, fault or scheduling
	 * while the diagnostic root differs from current->mm.
	 */
	local_irq_save(flags);
	BUG_ON(gflux_aspace_switch(other[0]));
	BUG_ON(gflux_aspace_switch(mm));
	path_counters(before);
	ticks = path_ticks();
	for (i = 0; i < 32; i++) {
		BUG_ON(gflux_aspace_switch(other[0]));
		BUG_ON(gflux_aspace_switch(mm));
		BUG_ON(READ_ONCE(*(u64 *)TEST_ANON_ADDRESS) != original);
	}
	ticks = path_ticks() - ticks;
	path_counters(after);
	BUG_ON(after[GFLUX_PATH_PCID_HITS] - before[GFLUX_PATH_PCID_HITS] !=
	       ((ecx & BIT(17)) ? 64 : 0));
	BUG_ON(after[GFLUX_PATH_CR3_FLUSHES] - before[GFLUX_PATH_CR3_FLUSHES] !=
	       ((ecx & BIT(17)) ? 0 : 64));
	BUG_ON(after[GFLUX_PATH_TLB_ALL_FLUSHES] != before[GFLUX_PATH_TLB_ALL_FLUSHES]);

	/* The receiving CPU owns its PCID assignment. A private fence must
	 * refresh the changed leaf without discarding an unrelated cached mm.
	 */
	{
		u32 leaf = 0, b, c = 0, d;
		bool targeted = false;

		asm volatile("cpuid" : "+a"(leaf), "=b"(b), "+c"(c), "=d"(d));
		if (leaf >= 7 && (ecx & BIT(17))) {
			leaf = 7; c = 0;
			asm volatile("cpuid" : "+a"(leaf), "=b"(b), "+c"(c), "=d"(d));
			targeted = b & BIT(10);
		}
		if (targeted) {
			replacement = (pte_val(saved) & ~GFLUX_PFN_MASK) |
				(pte_val(READ_ONCE(*test_pte(mm, TEST_FILE_ADDRESS))) & GFLUX_PFN_MASK);
			set_pte_at(mm, TEST_ANON_ADDRESS, ptep, __pte(replacement));
			path_counters(stale_before);
			BUG_ON(gflux_aspace_invalidate(mm, TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE));
			BUG_ON(READ_ONCE(*(u64 *)TEST_ANON_ADDRESS) != TEST_FILE_VALUE);
			BUG_ON(gflux_aspace_switch(other[0]) || gflux_aspace_switch(mm));
			path_counters(stale_after);
			BUG_ON(stale_after[GFLUX_PATH_PCID_HITS] - stale_before[GFLUX_PATH_PCID_HITS] != 2);
			BUG_ON(stale_after[GFLUX_PATH_CR3_FLUSHES] != stale_before[GFLUX_PATH_CR3_FLUSHES]);
			BUG_ON(stale_after[GFLUX_PATH_TLB_ALL_FLUSHES] != stale_before[GFLUX_PATH_TLB_ALL_FLUSHES]);
			set_pte_at(mm, TEST_ANON_ADDRESS, ptep, saved);
			BUG_ON(gflux_aspace_invalidate(mm, TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE));
			BUG_ON(READ_ONCE(*(u64 *)TEST_ANON_ADDRESS) != original);
			/* Global flush does not reload the currently active CR3. Its
			 * tag can refill immediately, even while cache validity is
			 * reset; a later private fence must still find/invalidate it.
			 */
			BUG_ON(gflux_aspace_invalidate(&init_mm, 0, PAGE_SIZE));
			BUG_ON(READ_ONCE(*(u64 *)TEST_ANON_ADDRESS) != original);
			set_pte_at(mm, TEST_ANON_ADDRESS, ptep, __pte(replacement));
			BUG_ON(gflux_aspace_invalidate(mm, TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE));
			BUG_ON(READ_ONCE(*(u64 *)TEST_ANON_ADDRESS) != TEST_FILE_VALUE);
			set_pte_at(mm, TEST_ANON_ADDRESS, ptep, saved);
			BUG_ON(gflux_aspace_invalidate(mm, TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE));
			BUG_ON(READ_ONCE(*(u64 *)TEST_ANON_ADDRESS) != original);
			BUG_ON(gflux_aspace_switch(other[0]) || gflux_aspace_switch(mm));
		}
		pr_info("gflux private PCID fence passed: targeted=%u active_remap=%u unrelated_tag_retained=%u post_global_refill=%u\n",
			targeted, targeted, targeted, targeted);
	}

	/* Populate A's translation, leave A inactive, then replace its leaf.
	 * No active CPU needs an IPI; a tagged reactivation MUST flush stale A.
	 * Both folios remain pinned by their original VMAs throughout the probe.
	 */
	BUG_ON(original == TEST_FILE_VALUE);
	BUG_ON(gflux_aspace_switch(other[0]));
	path_counters(stale_before);
	replacement = (pte_val(saved) & ~GFLUX_PFN_MASK) |
		(pte_val(READ_ONCE(*test_pte(mm, TEST_FILE_ADDRESS))) & GFLUX_PFN_MASK);
	set_pte_at(mm, TEST_ANON_ADDRESS, ptep, __pte(replacement));
	BUG_ON(gflux_aspace_invalidate(mm, TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE));
	BUG_ON(gflux_aspace_switch(mm));
	BUG_ON(READ_ONCE(*(u64 *)TEST_ANON_ADDRESS) != TEST_FILE_VALUE);
	path_counters(stale_after);
	BUG_ON(stale_after[GFLUX_PATH_CR3_FLUSHES] - stale_before[GFLUX_PATH_CR3_FLUSHES] != 1);
	BUG_ON(stale_after[GFLUX_PATH_PCID_HITS] != stale_before[GFLUX_PATH_PCID_HITS] ||
	       stale_after[GFLUX_PATH_TLB_ALL_FLUSHES] != stale_before[GFLUX_PATH_TLB_ALL_FLUSHES] ||
	       stale_after[GFLUX_PATH_TLB_IPIS] != stale_before[GFLUX_PATH_TLB_IPIS]);
	set_pte_at(mm, TEST_ANON_ADDRESS, ptep, saved);
	BUG_ON(gflux_aspace_invalidate(mm, TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE));
	BUG_ON(READ_ONCE(*(u64 *)TEST_ANON_ADDRESS) != original);
	/* Exceed the CPU's cache capacity, then reuse an old hardware tag. */
	for (i = 0; i < ARRAY_SIZE(other); i++)
		BUG_ON(gflux_aspace_switch(other[i]));
	BUG_ON(gflux_aspace_switch(mm));
	BUG_ON(READ_ONCE(*(u64 *)TEST_ANON_ADDRESS) != original);
	local_irq_restore(flags);
	for (i = 0; i < ARRAY_SIZE(other); i++)
		mmput(other[i]);
	pr_info("gflux native PCID test passed: enabled=%u switches=64 hits=%llu cr3_flush=%llu all_flush=0 inactive_remap=1 tag_reuse=1 syscalls=%llu tlb_ipi=%llu roundtrip_ticks=%llu\n",
		!!(ecx & BIT(17)), after[GFLUX_PATH_PCID_HITS] - before[GFLUX_PATH_PCID_HITS],
		after[GFLUX_PATH_CR3_FLUSHES] - before[GFLUX_PATH_CR3_FLUSHES],
		after[GFLUX_PATH_SYSCALLS] - before[GFLUX_PATH_SYSCALLS] - 1,
		after[GFLUX_PATH_TLB_IPIS] - before[GFLUX_PATH_TLB_IPIS], ticks / 32);
}

static void native_kernel_pcid_test(struct mm_struct *mm)
{
	struct page *pages[2];
	void *alias;
	pte_t *ptep;
	u64 before[GFLUX_PATH_COUNTER_COUNT], after[GFLUX_PATH_COUNTER_COUNT];
	unsigned long flags, entry;
	u32 eax = 1, ebx, ecx, edx;
	unsigned int i;

	asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
	pages[0] = alloc_page(GFP_KERNEL);
	pages[1] = alloc_page(GFP_KERNEL);
	BUG_ON(!pages[0] || !pages[1]);
	*(u64 *)page_address(pages[0]) = 0x12345678;
	*(u64 *)page_address(pages[1]) = 0xabcdef01;
	/* A private test VA in the shared kernel template. Make its translation
	 * non-global so this exercises tag 0, not merely a global TLB entry.
	 */
	alias = vmap(pages, 1, VM_MAP,
		     __pgprot(pgprot_val(PAGE_KERNEL) & ~_PAGE_GLOBAL));
	BUG_ON(!alias);
	ptep = test_pte(&init_mm, (unsigned long)alias);
	local_irq_save(flags);
	BUG_ON(gflux_aspace_switch(NULL));
	BUG_ON(READ_ONCE(*(u64 *)alias) != 0x12345678);
	BUG_ON(gflux_aspace_switch(mm));
	path_counters(before);
	for (i = 0; i < 32; i++) {
		BUG_ON(gflux_aspace_switch(NULL));
		BUG_ON(READ_ONCE(*(u64 *)alias) != 0x12345678);
		BUG_ON(gflux_aspace_switch(mm));
	}
	path_counters(after);
	BUG_ON(after[GFLUX_PATH_PCID_HITS] - before[GFLUX_PATH_PCID_HITS] !=
	       ((ecx & BIT(17)) ? 64 : 0));
	BUG_ON(after[GFLUX_PATH_CR3_FLUSHES] - before[GFLUX_PATH_CR3_FLUSHES] !=
	       ((ecx & BIT(17)) ? 0 : 64));
	/* Tag 0 is inactive here. A shared-map fence must clear its cached
	 * eligibility and invalidate the actual A translation before B is used.
	 */
	entry = (pte_val(READ_ONCE(*ptep)) & ~GFLUX_PFN_MASK) |
		page_to_phys(pages[1]);
	set_pte_at(&init_mm, (unsigned long)alias, ptep, __pte(entry));
	BUG_ON(gflux_aspace_invalidate(&init_mm, (unsigned long)alias,
				      (unsigned long)alias + PAGE_SIZE));
	path_counters(before);
	BUG_ON(gflux_aspace_switch(NULL));
	BUG_ON(READ_ONCE(*(u64 *)alias) != 0xabcdef01);
	path_counters(after);
	BUG_ON(after[GFLUX_PATH_CR3_FLUSHES] - before[GFLUX_PATH_CR3_FLUSHES] != 1);
	BUG_ON(gflux_aspace_switch(mm));
	local_irq_restore(flags);
	vunmap(alias);
	__free_page(pages[0]);
	__free_page(pages[1]);
	pr_info("gflux kernel PCID test passed: enabled=%u switches=64 shared_remap=1 fence_rebind_flush=1\n",
		!!(ecx & BIT(17)));
}

enum tlb_probe_root {
	TLB_PROBE_USER,
	TLB_PROBE_KERNEL,
	TLB_PROBE_LAZY,
};

struct smp_tlb_probe {
	struct mm_struct *mm;
	struct completion ready, done;
	unsigned int release;
	unsigned long address;
	enum tlb_probe_root root;
	u64 original, ipis, flushes;
};

static int smp_tlb_reader(void *argument)
{
	struct smp_tlb_probe *probe = argument;
	u64 before[GFLUX_PATH_COUNTER_COUNT], after[GFLUX_PATH_COUNTER_COUNT];
	u64 deadline;
	unsigned long flags;

	kthread_use_mm(probe->mm);
	if (probe->root == TLB_PROBE_LAZY) {
		/* Cache the old PFN before becoming dormant. No private user
		 * access is legal until the equal-active_mm rebind below.
		 */
		BUG_ON(READ_ONCE(*(u64 *)probe->address) != probe->original);
		preempt_disable();
		kthread_unuse_mm(probe->mm);
		BUG_ON(current->mm || current->active_mm != probe->mm);
		BUG_ON(gflux_aspace_root() != __pa(init_mm.pgd));
	}
	local_irq_save(flags);
	if (probe->root == TLB_PROBE_KERNEL)
		BUG_ON(gflux_aspace_switch(NULL));
	/* Populate a real remote translation and keep this root active even
	 * though Linux notifications are masked. R0 TLB control must progress. */
	if (probe->root != TLB_PROBE_LAZY)
		BUG_ON(READ_ONCE(*(u64 *)probe->address) != probe->original);
	path_counters(before);
	deadline = path_ticks() + 5 * gflux_tsc_hz;
	complete(&probe->ready);
	while (!smp_load_acquire(&probe->release)) {
		BUG_ON(path_ticks() > deadline);
		cpu_relax();
	}
	BUG_ON(!irqs_disabled());
	if (probe->root == TLB_PROBE_LAZY)
		switch_mm(probe->mm, probe->mm, current);
	BUG_ON(READ_ONCE(*(u64 *)probe->address) != TEST_FILE_VALUE);
	path_counters(after);
	probe->ipis = after[GFLUX_PATH_TLB_IPIS] - before[GFLUX_PATH_TLB_IPIS];
	probe->flushes = after[GFLUX_PATH_TLB_ALL_FLUSHES] - before[GFLUX_PATH_TLB_ALL_FLUSHES];
	/* A private-context invalidation is not an all-context flush. The
	 * replaced-value check above proves revocation; shared kernel mappings
	 * must still flush every cached context.
	 */
	if (probe->root == TLB_PROBE_LAZY)
		BUG_ON(probe->ipis);
	else
		BUG_ON(!probe->ipis || (probe->root == TLB_PROBE_KERNEL && !probe->flushes));
	if (probe->root == TLB_PROBE_KERNEL)
		BUG_ON(gflux_aspace_switch(probe->mm));
	local_irq_restore(flags);
	if (probe->root != TLB_PROBE_LAZY)
		kthread_unuse_mm(probe->mm);
	/* Do not leave a Linux lazy-mm reference on this CPU after the test. */
	kthread_use_mm(&init_mm);
	kthread_unuse_mm(&init_mm);
	if (probe->root == TLB_PROBE_LAZY)
		preempt_enable();
	complete(&probe->done);
	return 0;
}

static void native_smp_tlb_case(struct mm_struct *mm, enum tlb_probe_root root)
{
	struct smp_tlb_probe probe = { .mm = mm, .root = root,
		.address = TEST_ANON_ADDRESS };
	bool kernel_root = root == TLB_PROBE_KERNEL;
	struct mm_struct *mapping_mm = kernel_root ? &init_mm : mm;
	struct task_struct *reader;
	struct page *page;
	void *alias = NULL;
	pte_t *ptep, saved;
	unsigned long replacement, flags;
	unsigned int target;
	u64 ticks;

	if (num_online_cpus() < 2)
		return;
	if (kernel_root) {
		/* Keep the original VMA's page pinned; only this private alias is
		 * modified. Non-global ensures the remote read populates PCID 0.
		 */
		page = pte_page(READ_ONCE(*test_pte(mm, TEST_ANON_ADDRESS)));
		alias = vmap(&page, 1, VM_MAP,
			     __pgprot(pgprot_val(PAGE_KERNEL) & ~_PAGE_GLOBAL));
		BUG_ON(!alias);
		probe.address = (unsigned long)alias;
	}
	ptep = test_pte(mapping_mm, probe.address);
	saved = READ_ONCE(*ptep);
	migrate_disable();
	target = cpumask_any_but(cpu_online_mask, smp_processor_id());
	probe.original = READ_ONCE(*(u64 *)probe.address);
	BUG_ON(probe.original == TEST_FILE_VALUE);
	init_completion(&probe.ready);
	init_completion(&probe.done);
	reader = kthread_create(smp_tlb_reader, &probe, "gflux-smp-tlb");
	BUG_ON(IS_ERR(reader));
	kthread_bind(reader, target);
	get_task_struct(reader);
	wake_up_process(reader);
	wait_for_completion(&probe.ready);
	/* Both base folios stay mapped/pinned by the original VMAs. Only these
	 * two test tasks access this mm; neither can fault or write this leaf. */
	local_irq_save(flags);
	replacement = (pte_val(saved) & ~GFLUX_PFN_MASK) |
		(pte_val(READ_ONCE(*test_pte(mm, TEST_FILE_ADDRESS))) & GFLUX_PFN_MASK);
	set_pte_at(mapping_mm, probe.address, ptep, __pte(replacement));
	ticks = path_ticks();
	BUG_ON(gflux_aspace_invalidate(mapping_mm, probe.address, probe.address + PAGE_SIZE));
	ticks = path_ticks() - ticks;
	BUG_ON(READ_ONCE(*(u64 *)probe.address) != TEST_FILE_VALUE);
	smp_store_release(&probe.release, 1);
	local_irq_restore(flags);
	wait_for_completion(&probe.done);
	kthread_stop(reader);
	put_task_struct(reader);
	set_pte_at(mapping_mm, probe.address, ptep, saved);
	BUG_ON(gflux_aspace_invalidate(mapping_mm, probe.address, probe.address + PAGE_SIZE));
	BUG_ON(READ_ONCE(*(u64 *)probe.address) != probe.original);
	migrate_enable();
	if (alias)
		vunmap(alias);
	pr_info("gflux %s SMP TLB test passed: remote_cpu=%u active_during_fence=%u irqoff_progress=1 replaced_pfn=1 restored=1 remote_ipis=%llu remote_all_flushes=%llu fence_ticks=%llu\n",
		kernel_root ? "kernel" : root == TLB_PROBE_LAZY ? "lazy" : "Linux",
		target, root != TLB_PROBE_LAZY, probe.ipis, probe.flushes, ticks);
}

static void native_smp_tlb_test(struct mm_struct *mm)
{
	native_smp_tlb_case(mm, TLB_PROBE_USER);
	native_smp_tlb_case(mm, TLB_PROBE_KERNEL);
	native_smp_tlb_case(mm, TLB_PROBE_LAZY);
}

static void native_huge_test(struct mm_struct *mm)
{
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
	unsigned long address = TEST_ANON_ADDRESS + 8 * PMD_SIZE;
	unsigned long old;
	pmd_t *pmd;
	u64 value = TEST_MAIN_TAG;

	BUG_ON(vm_mmap(NULL, address, PMD_SIZE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, 0) != address);
	BUG_ON(sys_madvise(address, PMD_SIZE, MADV_HUGEPAGE));
	BUG_ON(put_user(value, (u64 __user *)address));
	/* Linux disables automatic THP below 512 MiB. MADV_COLLAPSE is the
	 * explicit, synchronous API and does not change global THP policy.
	 */
	BUG_ON(sys_madvise(address, PMD_SIZE, MADV_COLLAPSE));
	pmd = pmd_off(mm, address);
	old = pmd_val(READ_ONCE(*pmd));
	BUG_ON(!pmd_trans_huge(__pmd(old)) ||
	       (old & _PAGE_PKEY_MASK) != _PAGE_APP_KEY || !(old & _PAGE_NX));
	BUG_ON(sys_mprotect(address, PMD_SIZE, PROT_READ));
	BUG_ON(put_user(value, (u64 __user *)address) != -EFAULT);
	BUG_ON(sys_mprotect(address, PMD_SIZE, PROT_READ | PROT_WRITE));
	BUG_ON(put_user(value, (u64 __user *)(address + PMD_SIZE - sizeof(value))));
	BUG_ON(sys_mprotect(address, PMD_SIZE, PROT_NONE));
	BUG_ON(!pmd_trans_huge(READ_ONCE(*pmd)));
	BUG_ON(get_user(value, (u64 __user *)address) != -EFAULT);
	BUG_ON(vm_munmap(address, PMD_SIZE));
	pr_info("gflux native huge PTE test passed: hardware_pmd=1 protection=1 teardown=1 protnone=1\n");
#endif
}

static void notify_pending_test(void)
{
#ifdef CONFIG_SMP
	struct gflux_notify_state *notify;
	unsigned long flags;
	u64 pending_mask = BIT_ULL(GFLUX_NOTIFY_IPI_BASE + GFLUX_IPI_RESCHED) |
			   BIT_ULL(GFLUX_NOTIFY_IPI_BASE + GFLUX_IPI_CALLFUNC);
	unsigned int cpu, before, round;

	/* Stay on this logical CPU while enabling IRQs exercises the real R0
	 * poll -> UINTR entry -> Linux IRQ -> return path. Empty call-function
	 * and reschedule IPIs are safe; no synthetic C handler is involved.
	 */
	preempt_disable();
	cpu = smp_processor_id();
	notify = gflux_current_notify();
	BUG_ON(irqs_disabled());
	for (round = 0; round < TEST_NOTIFY_ROUNDS; round++) {
		local_irq_save(flags);
		before = kstat_irqs_cpu(GFLUX_IRQ_IPI, cpu);
		BUG_ON(gflux_notify_send(cpu, GFLUX_NOTIFY_IPI_BASE + GFLUX_IPI_RESCHED));
		BUG_ON(gflux_notify_send(cpu, GFLUX_NOTIFY_IPI_BASE + GFLUX_IPI_RESCHED));
		BUG_ON(gflux_notify_send(cpu, GFLUX_NOTIFY_IPI_BASE + GFLUX_IPI_CALLFUNC));
		BUG_ON(!irqs_disabled());
		BUG_ON(kstat_irqs_cpu(GFLUX_IRQ_IPI, cpu) != before);
		BUG_ON((gflux_notify_pending(notify) & pending_mask) != pending_mask);
		local_irq_restore(flags);
		BUG_ON(irqs_disabled());
		BUG_ON(gflux_notify_pending(notify) & pending_mask);
		BUG_ON(kstat_irqs_cpu(GFLUX_IRQ_IPI, cpu) != before + 2);
	}
	preempt_enable();
	pr_info("gflux notification test passed: irqoff_pending=1 same_bit_coalesced=1 two_vectors=1 r0_irq_entry=1 rounds=%u\n",
		TEST_NOTIFY_ROUNDS);
#else
	pr_info("gflux notification test skipped: CONFIG_SMP=0\n");
#endif
}

struct probe_result {
	u64 value, fsbase, xmm, mxcsr, flags, bad_gprs;
};
static_assert(sizeof(struct probe_result) == 48);
extern void gflux_fault_probe(unsigned long address,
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

struct copy_fault_test {
	struct mm_struct *mm;
	struct folio *folio;
	struct task_struct *reader;
	struct completion start, published, resolved;
	bool reader_blocked, mmap_released, drained;
};

static int copy_fault_writer(void *argument)
{
	struct copy_fault_test *test = argument;

	wait_for_completion(&test->start);
	msleep(20);
	test->reader_blocked = !!READ_ONCE(test->reader->__state);
	kthread_use_mm(test->mm);
	/* Distinguish a genuine SRCU dependency from a fault still holding
	 * mmap_lock, which would stall the publisher before the grace period.
	 */
	test->mmap_released = down_write_trylock(&test->mm->mmap_lock);
	if (test->mmap_released)
		up_write(&test->mm->mmap_lock);
	mutex_lock(&test->mm->context.rewrite_mutex);
	/* Even an unrelated range drains this mm's old copies. */
	gflux_rewrite_range_publish(TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE);
	gflux_rewrite_range_publish(0, 0);
	mutex_unlock(&test->mm->context.rewrite_mutex);
	kthread_unuse_mm(test->mm);
	complete(&test->published);
	return 0;
}

static int copy_fault_resolver(void *argument)
{
	struct copy_fault_test *test = argument;

	/* Model a resolver which must change a mapping in the faulting mm.
	 * The timeout releases the folio only to recover a broken implementation;
	 * the caller then fails the test instead of leaving the VM hung forever.
	 */
	test->drained = !!wait_for_completion_timeout(&test->published, HZ);
	if (test->drained) {
		kthread_use_mm(test->mm);
		BUG_ON(sys_gflux_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE,
					 PROT_READ | PROT_WRITE));
		kthread_unuse_mm(test->mm);
	}
	folio_unlock(test->folio);
	complete(&test->resolved);
	return 0;
}

static void copy_fault_drain_test(struct mm_struct *mm, struct file *file,
				      struct folio *folio)
{
	struct copy_fault_test test = { .mm = mm, .folio = folio, .reader = current };
	struct task_struct *writer, *resolver;
	struct vm_operations_struct operations;
	struct vm_area_struct *vma;
	unsigned long address = TEST_FILE_ADDRESS + PAGE_SIZE;
	u64 value = 0;

	BUG_ON(vm_mmap(file, address, PAGE_SIZE, PROT_READ,
		       MAP_PRIVATE | MAP_FIXED_NOREPLACE, 0) != address);
	/* Use the common file fault path on this resident, uptodate page.
	 * Unlike shmem's folio_lock(), filemap_fault drops mmap_lock while
	 * waiting. This scoped VMA adapter does not alter the backing file's
	 * operations, and is kept alive until both workers and the VMA retire.
	 */
	BUG_ON(!folio_test_uptodate(folio));
	mmap_write_lock(mm);
	vma = vma_lookup(mm, address);
	BUG_ON(!vma);
	operations = *vma->vm_ops;
	operations.fault = filemap_fault;
	vma->vm_ops = &operations;
	mmap_write_unlock(mm);
	init_completion(&test.start);
	init_completion(&test.published);
	init_completion(&test.resolved);
	folio_lock(folio);
	writer = kthread_create(copy_fault_writer, &test, "gflux-copy-writer");
	resolver = kthread_create(copy_fault_resolver, &test, "gflux-copy-resolver");
	BUG_ON(IS_ERR(writer) || IS_ERR(resolver));
	get_task_struct(writer);
	get_task_struct(resolver);
	wake_up_process(writer);
	wake_up_process(resolver);
	complete(&test.start);
	BUG_ON(copy_from_user(&value, (void __user *)address, sizeof(value)));
	wait_for_completion(&test.resolved);
	kthread_stop(writer);
	kthread_stop(resolver);
	put_task_struct(writer);
	put_task_struct(resolver);
	pr_info("gflux copy fault drain: blocked=%u drained=%u value=%u mmap_released=%u\n",
		test.reader_blocked, test.drained, value == TEST_FILE_VALUE, test.mmap_released);
	BUG_ON(!test.reader_blocked || !test.mmap_released || !test.drained ||
	       value != TEST_FILE_VALUE);
	BUG_ON(vm_munmap(address, PAGE_SIZE));
}

static void copy_retry_test(struct mm_struct *mm)
{
	unsigned long address = TEST_COPY_ADDRESS;
	unsigned long length = TEST_COPY_PAGES * PAGE_SIZE;
	unsigned long stack = address + PMD_SIZE, irq_flags;
	u64 value = TEST_MAIN_TAG, result = 0;
	u64 __user *cross = (u64 __user *)(address + PAGE_SIZE - sizeof(value) / 2);
	void __user *tail = (void __user *)(address + length - sizeof(value) / 2);
	void __user *cold = (void __user *)(address + 3 * PAGE_SIZE);
	u8 bytes[sizeof(value)];
	unsigned int i;

	BUG_ON(vm_mmap(NULL, address, length, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, 0) != address);
	/* Both scalar store and load straddle a cold page boundary. */
	BUG_ON(put_user(value, cross));
	BUG_ON(gflux_aspace_invalidate(mm, address, address + 2 * PAGE_SIZE));
	BUG_ON(get_user(result, cross) || result != value);
	BUG_ON(clear_user((void __user *)(address + 2 * PAGE_SIZE), PAGE_SIZE));
	local_irq_save(irq_flags);
	BUG_ON(raw_copy_to_user(cold, &value, sizeof(value)) != sizeof(value));
	BUG_ON(!irqs_disabled());
	local_irq_restore(irq_flags);
	/* Nested pagefault-disable must not accidentally become sleepable. */
	pagefault_disable();
	BUG_ON(raw_copy_to_user(cold, &value, sizeof(value)) != sizeof(value));
	BUG_ON(!pagefault_disabled());
	pagefault_enable();
	BUG_ON(copy_to_user(cold, &value, sizeof(value)));
	/* A mapped/unmapped boundary keeps the exact residual and untouched
	 * destination tail; copy_from_user alone adds its documented zero fill.
	 */
	BUG_ON(raw_copy_to_user(tail, &value, sizeof(value)) != sizeof(value) / 2);
	memset(bytes, 0xa5, sizeof(bytes));
	BUG_ON(raw_copy_from_user(bytes, tail, sizeof(bytes)) != sizeof(bytes) / 2);
	BUG_ON(memcmp(bytes, &value, sizeof(value) / 2));
	for (i = sizeof(bytes) / 2; i < sizeof(bytes); i++)
		BUG_ON(bytes[i] != 0xa5);
	BUG_ON(copy_from_user(bytes, tail, sizeof(bytes)) != sizeof(bytes) / 2);
	for (i = sizeof(bytes) / 2; i < sizeof(bytes); i++)
		BUG_ON(bytes[i]);
	BUG_ON(clear_user(tail, sizeof(value)) != sizeof(value) / 2);
	/* x86 data loads from a write-only VMA remain legal after revocation. */
	BUG_ON(sys_mprotect(address, PAGE_SIZE, PROT_WRITE));
	BUG_ON(get_user(result, (u64 __user *)address));
	BUG_ON(sys_mprotect(address, PAGE_SIZE, PROT_NONE));
	BUG_ON(get_user(result, (u64 __user *)address) != -EFAULT);
	BUG_ON(vm_munmap(address, length));
	BUG_ON(vm_mmap(NULL, stack, PAGE_SIZE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_GROWSDOWN,
		       0) != stack);
	BUG_ON(put_user(value, (u64 __user *)(stack - sizeof(value))));
	BUG_ON(get_user(result, (u64 __user *)(stack - sizeof(value))) || result != value);
	BUG_ON(vm_munmap(stack - PAGE_SIZE, 2 * PAGE_SIZE));
	pr_info("gflux copy retry test passed: cold_write=1 cross_page=1 cold_clear=1 nofault=1 partial=1 zero_tail=1 stack_growth=1 permissions=1\n");
}

struct rewrite_test {
	struct mm_struct *mm;
	struct completion armed, done;
	bool copy_blocked, gup_blocked, inflight_done;
};

static int rewrite_state_inflight_copy(void *argument)
{
	struct rewrite_test *test = argument;
	struct gflux_uaccess_guard guard;
	u64 value = TEST_MAIN_TAG;

	kthread_use_mm(test->mm);
	BUG_ON(!gflux_uaccess_begin((void __user *)TEST_ANON_ADDRESS,
					 sizeof(value), &guard));
	complete(&test->armed);
	msleep(20);
	/* Model a copy preempted after admission but before the actual store. */
	BUG_ON(copy_user_generic((void *)TEST_ANON_ADDRESS, &value, sizeof(value)));
	WRITE_ONCE(test->inflight_done, true);
	gflux_uaccess_end(&guard);
	kthread_unuse_mm(test->mm);
	mmput(test->mm);
	complete(&test->done);
	return 0;
}

static int rewrite_state_competitor(void *argument)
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

		test->copy_blocked &= gflux_rewrite_copy_to_user(address,
					&value, sizeof(value)) == sizeof(value);
	}
	test->gup_blocked = get_user_pages_unlocked(TEST_ANON_ADDRESS, 1, NULL,
						  FOLL_WRITE) == -EFAULT;
	kthread_unuse_mm(test->mm);
	mmput(test->mm);
	complete(&test->done);
	return 0;
}

static void rewrite_state_transaction_test(struct mm_struct *mm)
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
	BUG_ON(gflux_uaccess_range_allowed((void __user *)(TASK_SIZE - 1), 2));
	BUG_ON(gflux_uaccess_range_allowed((void __user *)rewrite_state_transaction_test, 2));
	mutex_lock(&mm->context.rewrite_mutex);
	init_completion(&test.armed);
	init_completion(&test.done);
	mmget(mm);
	worker = kthread_create(rewrite_state_inflight_copy, &test, "gflux-old-copy");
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
	BUG_ON(gflux_rewrite_pin(TEST_ANON_ADDRESS, PAGE_SIZE, &hold) != -EBUSY);
	put_page(external);
	BUG_ON(gflux_rewrite_pin(TEST_ANON_ADDRESS, PAGE_SIZE, &hold));
	BUG_ON(gflux_aspace_rewrite_begin(mm, TEST_ANON_ADDRESS, PAGE_SIZE));
	BUG_ON(pte_val(READ_ONCE(*test_pte(mm, TEST_ANON_ADDRESS))) & _PAGE_PKEY_MASK);
	BUG_ON(get_user_pages_unlocked(TEST_ANON_ADDRESS, 1, NULL, FOLL_WRITE) != 1);
	reinit_completion(&test.done);
	mmget(mm);
	worker = kthread_create(rewrite_state_competitor, &test, "gflux-rewrite-test");
	BUG_ON(IS_ERR(worker));
	get_task_struct(worker);
	wake_up_process(worker);
	wait_for_completion(&test.done);
	kthread_stop(worker);
	put_task_struct(worker);
	BUG_ON(!test.copy_blocked || !test.gup_blocked);
	/* A generic callback in the owner's task is not an internal rewrite copy. */
	BUG_ON(get_user(value, (u64 __user *)TEST_ANON_ADDRESS) != -EFAULT);
	BUG_ON(gflux_rewrite_copy_from_user(&value,
				 (void __user *)TEST_ANON_ADDRESS, sizeof(value)));
	BUG_ON(value != TEST_MAIN_TAG);
	BUG_ON(sys_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_EXEC));
	BUG_ON(pte_val(READ_ONCE(*test_pte(mm, TEST_ANON_ADDRESS))) & _PAGE_PKEY_MASK);
	BUG_ON(gflux_aspace_rewrite_end(mm, TEST_ANON_ADDRESS, PAGE_SIZE));
	BUG_ON((pte_val(READ_ONCE(*test_pte(mm, TEST_ANON_ADDRESS))) & _PAGE_PKEY_MASK) !=
	       _PAGE_APP_KEY);
	pr_info("gflux native rewrite test passed: key0_during_publish=1 key1_after_fence=1\n");
	gflux_rewrite_unpin(&hold);
	gflux_rewrite_range_publish(0, 0);
	mutex_unlock(&mm->context.rewrite_mutex);
	BUG_ON(get_user_pages_unlocked(TEST_ANON_ADDRESS, 1, NULL,
				      FOLL_WRITE | FOLL_FORCE) != -EFAULT);
	BUG_ON(sys_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_WRITE));
	pr_info("gflux rewrite transaction test passed: owner_copy=1 competing_copy=1 competing_gup=1 forced_rx_gup=1 kernel_uaccess=1 inflight_copy=1 outstanding_refs=1 owner_scope=1\n");
#ifdef CONFIG_GFLUX_MPK
	/* Writable executable VMAs use NX XOL backing, so writable GUP is no
	 * stronger than an ordinary application store. A retained writer must
	 * nevertheless block later direct-execution publication.
	 */
	BUG_ON(sys_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE,
			    PROT_READ | PROT_WRITE | PROT_EXEC));
	BUG_ON(get_user_pages_unlocked(TEST_ANON_ADDRESS, 1, &external,
				      FOLL_WRITE | FOLL_FORCE) != 1);
	BUG_ON((pte_val(READ_ONCE(*test_pte(mm, TEST_ANON_ADDRESS))) &
		(_PAGE_XOL | _PAGE_NX)) != (_PAGE_XOL | _PAGE_NX));
	BUG_ON(sys_gflux_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE,
				 PROT_READ | PROT_EXEC) != -EBUSY);
	BUG_ON(!(pte_val(READ_ONCE(*test_pte(mm, TEST_ANON_ADDRESS))) & _PAGE_NX));
	put_page(external);
	BUG_ON(sys_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_WRITE));
	pr_info("gflux XOL write admission passed: writable_gup=1 hardware_nx=1 retained_writer_blocks_rx=1\n");
	{
		/* Undecodable data containing WRPKRU may be readable, but never
		 * directly executable. The per-page fallback must retain hardware NX.
		 */
		u8 bad[18] = { [0 ... 14] = 0x66, [15] = 0x0f, [16] = 0x01, [17] = 0xef };
		const u8 flux_gate[] = { 0xff, 0x14, 0x25, 0x08, 0, 0x10, 0 };
		long error;

		BUG_ON(copy_to_user((void __user *)TEST_ANON_ADDRESS, bad, sizeof(bad)));
		BUG_ON(sys_gflux_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_EXEC));
		BUG_ON((pte_val(READ_ONCE(*test_pte(mm, TEST_ANON_ADDRESS))) &
			(_PAGE_XOL | _PAGE_NX)) != (_PAGE_XOL | _PAGE_NX));
		BUG_ON(sys_gflux_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_WRITE));
		/* A Flux gate requiring instruction-aware adaptation must not be
		 * silently left as a CALL. Keep a real failed-transaction test too.
		 */
		BUG_ON(copy_to_user((void __user *)(TEST_ANON_ADDRESS + 32), flux_gate, sizeof(flux_gate)));
		error = sys_gflux_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_EXEC);
		BUG_ON(error != -EOPNOTSUPP && error != -ENOEXEC);
		mutex_lock(&mm->context.rewrite_mutex);
		gflux_rewrite_range_publish(TEST_ANON_ADDRESS, TEST_ANON_ADDRESS + PAGE_SIZE);
		/* A leaked prior transaction would make BEGIN return EBUSY. */
		BUG_ON(gflux_aspace_rewrite_begin(mm, TEST_ANON_ADDRESS, PAGE_SIZE));
		BUG_ON(gflux_aspace_rewrite_end(mm, TEST_ANON_ADDRESS, PAGE_SIZE));
		gflux_rewrite_range_publish(0, 0);
		mutex_unlock(&mm->context.rewrite_mutex);
		BUG_ON(sys_mprotect(TEST_ANON_ADDRESS, PAGE_SIZE, PROT_READ | PROT_WRITE));
		pr_info("gflux MPK failed-rewrite cleanup passed: transaction_reusable=1\n");
	}
#endif
}

static void gs_syscall_test(void)
{
	unsigned long original, after, flags;
	long result;

	local_irq_save(flags);
	asm volatile("rdgsbase %0" : "=r"(original));
	result = gflux_abi_syscall1(GFLUX_R0_SYSCALL_SET_GSBASE, ~0UL);
	asm volatile("rdgsbase %0" : "=r"(after));
	BUG_ON(result != -EINVAL || original != after);
	wrgsbase(original);
	asm volatile("rdgsbase %0" : "=r"(after));
	BUG_ON(original != after);
	local_irq_restore(flags);
	pr_info("gflux GS syscall test passed: restore=1 rejected_base_unchanged=1\n");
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
	gflux_fault_probe(TEST_ANON_ADDRESS, &test->worker_result,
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

static long test_drop_lazy_mm(void *unused)
{
	/* work_on_cpu runs a real kernel task. Switching it to init_mm drops
	 * that CPU's inherited Linux lazy reference through the normal MM API. */
	kthread_use_mm(&init_mm);
	kthread_unuse_mm(&init_mm);
	return 0;
}

static void native_lazy_mm_test(struct mm_struct *mm)
{
	u64 before[GFLUX_PATH_COUNTER_COUNT], after[GFLUX_PATH_COUNTER_COUNT];
	unsigned long flags;
	u64 value;
	unsigned int i;

	local_irq_save(flags);
	BUG_ON(current->mm || current->active_mm != mm);
	BUG_ON(gflux_aspace_root() != __pa(init_mm.pgd));
	switch_mm(mm, mm, current);
	BUG_ON(gflux_abi_syscall1(GFLUX_R0_SYSCALL_MM_ROOT,
				mm->context.aspace_handle) != __pa(mm->pgd));
	path_counters(before);
	for (i = 0; i < 32; i++) {
		enter_lazy_tlb(mm, current);
		BUG_ON(gflux_aspace_root() != __pa(init_mm.pgd));
		switch_mm(mm, mm, current);
		BUG_ON(gflux_aspace_root() != __pa(mm->pgd));
	}
	path_counters(after);
	BUG_ON(after[GFLUX_PATH_MM_SWITCHES] - before[GFLUX_PATH_MM_SWITCHES] != 64);
	BUG_ON(after[GFLUX_PATH_CR3_FLUSHES] != before[GFLUX_PATH_CR3_FLUSHES]);
	/* Fault return must describe the actual borrowed root. Also retain the
	 * explicit kernel-template diagnostic case, where active_mm differs.
	 */
	BUG_ON(copy_from_kernel_nofault(&value, (void *)TEST_BAD_ADDRESS,
				      sizeof(value)) != -EFAULT);
	BUG_ON(gflux_aspace_switch(NULL));
	BUG_ON(gflux_aspace_root() != __pa(init_mm.pgd));
	BUG_ON(copy_from_kernel_nofault(&value, (void *)TEST_BAD_ADDRESS,
				      sizeof(value)) != -EFAULT);
	BUG_ON(gflux_aspace_switch(mm));
	local_irq_restore(flags);
	pr_info("gflux lazy root return passed: borrowed_mm=1 kernel_root=1 nofault_fixup=1 borrowed_root=1 lazy_pairs=32 mm_switches=64\n");
}

static int fault_sync_reader(void *argument)
{
	struct reader_control *control = argument;
	struct fault_test test = { .reader = current };
	struct probe_result result = { };
	struct task_struct *worker;
	struct file *file;
	struct rlimit stack_limit = current->signal->rlim[RLIMIT_STACK];
	loff_t position = 0;
	u64 value = TEST_FILE_VALUE, faults = gflux_fault_count();
	unsigned long address, irq_flags, deadline;
	int before_exit_refs;
	long result_code;
	unsigned int cpu;

	wait_for_completion(&control->start);
	gs_syscall_test();
	notify_pending_test();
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
	gflux_layout_selftest(test.mm);
	rewrite_state_transaction_test(test.mm);

	init_completion(&test.armed);
	init_completion(&test.done);
	folio_lock(test.folio);
	mmget(test.mm);
	worker = kthread_run(fault_unlock_worker, &test, "gflux-fault-test");
	BUG_ON(IS_ERR(worker));
	/* Worker cannot exit until we arm it, so pin its task before that point. */
	get_task_struct(worker);
	complete(&test.armed);
	gflux_fault_probe(TEST_FILE_ADDRESS, &result, TEST_MAIN_TAG, 0);
	wait_for_completion(&test.done);
	kthread_stop(worker);
	put_task_struct(worker);
	BUG_ON(!test.reader_blocked);
	BUG_ON(!probe_valid(&result, TEST_FILE_VALUE, TEST_MAIN_TAG, TEST_READ_MXCSR));
	BUG_ON(!probe_valid(&test.worker_result, TEST_WORKER_TAG, TEST_WORKER_TAG, TEST_WRITE_MXCSR));
	copy_fault_drain_test(test.mm, file, test.folio);
	copy_retry_test(test.mm);
	native_pte_test(test.mm);
	native_pcid_test(test.mm);
	native_kernel_pcid_test(test.mm);
	native_smp_tlb_test(test.mm);
	native_huge_test(test.mm);
	local_fault_path_test();

	/* A fence invalidates TLB state, never revokes the actual Linux PTE. */
	BUG_ON(gflux_aspace_invalidate(test.mm, TEST_FILE_ADDRESS, TEST_FILE_ADDRESS + PAGE_SIZE));
	memset(&result, 0, sizeof(result));
	value = gflux_fault_count();
	gflux_fault_probe(TEST_FILE_ADDRESS, &result, TEST_MAIN_TAG, 0);
	BUG_ON(gflux_fault_count() != value);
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
	preempt_disable();
	kthread_unuse_mm(test.mm);
	native_lazy_mm_test(test.mm);
	preempt_enable();
	/* unuse_mm retains the software mm_count reference. The test rebinds
	 * its hardware root; switch away before dropping that lifetime.
	 */
	kthread_use_mm(&init_mm);
	kthread_unuse_mm(&init_mm);
	/* Other CPUs may still borrow this root. Drain their hardware and
	 * software lifetimes via ordinary scheduled kernel work. */
	for_each_online_cpu(cpu)
		BUG_ON(work_on_cpu(cpu, test_drop_lazy_mm, NULL));
	/* With >=512 MiB usable RAM, generic Linux enables THP and khugepaged
	 * can own an mm_count reference until mmput invokes khugepaged_exit.
	 * Keep our own structural reference across that real teardown; require
	 * all other references to drain before the final mmdrop, not before
	 * mmput has had a chance to release subsystem-owned references.
	 */
	BUG_ON(atomic_read(&test.mm->mm_users) != 1);
	before_exit_refs = atomic_read(&test.mm->mm_count);
	mmgrab(test.mm);
	mmput(test.mm);
	deadline = jiffies + 5 * HZ;
	while (atomic_read(&test.mm->mm_count) != 1 && time_before(jiffies, deadline))
		msleep(1);
	BUG_ON(atomic_read(&test.mm->mm_count) != 1);
	mmdrop(test.mm);
	rcu_barrier();
	gflux_pt_assert_reclaimed(test.mm);
	pr_info("gflux native PT lifecycle test passed: unlinked=1 fenced=1 rcu_reclaimed=1 before_exit_refs=%d final_ref_only=1\n",
		before_exit_refs);
	folio_put(test.folio);
	fput(file);
	faults = gflux_fault_count() - faults;
	BUG_ON(faults < 4);
	pr_info("gflux direct fault test passed: file_wait=1 task_switch=1 regs_fs_simd=1 fence_preserves_pte=1 irqoff_fixup=1 faults=%llu\n",
		faults);
	complete(&control->done);
	return 0;
}

static int __init fault_sync_selftest(void)
{
	struct reader_control control;
	struct task_struct *reader;

	/* Linux starts init through user_mode_thread(), not PF_KTHREAD. Use a
	 * real kthread so use_mm/unuse_mm retain their normal lifecycle contract.
	 */
	init_completion(&control.start);
	init_completion(&control.done);
	reader = kthread_run(fault_sync_reader, &control, "gflux-fault-reader");
	BUG_ON(IS_ERR(reader));
	get_task_struct(reader);
	complete(&control.start);
	wait_for_completion(&control.done);
	kthread_stop(reader);
	put_task_struct(reader);
	return 0;
}
late_initcall(fault_sync_selftest);
