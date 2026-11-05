// SPDX-License-Identifier: GPL-2.0
/*
 * Flux keeps Linux MM software mirrors in resident RAM. The host owns the
 * hardware hierarchy and initializes missing directories. Leaf UPTE operations
 * use read-only aliases of those protected tables; mirrors are never walked by hardware.
 */
#include <linux/atomic.h>
#include <linux/cpu.h>
#include <linux/list.h>
#include <linux/log2.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include "upf_internal.h"
#include <asm/host_mm.h>
#include <asm/pgalloc.h>
#include <asm/pgtable.h>
#include <asm/processor.h>
#include <asm/upf.h>
#include <asm/upf-tlb.h>
#include <flux/arch/riscv/upf-mm.h>
#include <uapi/asm/flux_ops.h>

#define VMALLOC_ROOTS ((VMALLOC_END - VMALLOC_START) / PGDIR_SIZE)
#define BOOT_TABLES (3 + VMALLOC_ROOTS)
#define DIRECTORY_EMPTY _PAGE_FAULT
#define TABLE_NATIVE_BOUND BIT(2)

static_assert(sizeof(pte_t) == FLUX_UPF_PTE_BYTES);
static_assert(PTRS_PER_PTE * sizeof(unsigned long) == PAGE_SIZE);

struct flux_upf_space {
	struct list_head retired;
	pgd_t *root;
	u64 ack;
	u64 bound;
	atomic64_t visited_harts;
	int key;
	bool submitted;
};

static unsigned long **native_pfns;
static unsigned long native_pfn_limit;
static unsigned long upf_pool_pages;
static unsigned long abi_pfns[FLUX_UPF_ABI_PAGES];
static unsigned long hart_mask;
static unsigned long *boot_tables;
static struct flux_upf_space boot_space;
static bool runtime_ready;
static atomic_t next_root_key = ATOMIC_INIT(0);
static DEFINE_SPINLOCK(retired_lock);
static LIST_HEAD(retired_spaces);
static DEFINE_PER_CPU(struct flux_upf_switch, switch_request);
static u64 cpu_hart_bits[NR_CPUS];
static DEFINE_PER_CPU(struct flux_upf_space *, active_space) = &boot_space;

pgd_t swapper_pg_dir[PTRS_PER_PGD];

/*
 * A direct two-level native-PFN index, populated once at registration.
 * No hash, root scan or PA-to-view registry is used by a page-table walk.
 */
static void __init build_native_index(void)
{
	const unsigned long *index = (const void *)FLUX_UPF_CATALOG_BASE;
	unsigned long i;

	for (i = 0; i < upf_pool_pages; i++)
		native_pfn_limit =
			max(native_pfn_limit, flux_upf_leaf_pfn(index[i]) + 1);
	native_pfns =
		memblock_alloc(DIV_ROUND_UP(native_pfn_limit, PTRS_PER_PTE) *
				       sizeof(*native_pfns),
			       PAGE_SIZE);
	for (i = 0; i < upf_pool_pages; i++) {
		unsigned long native = flux_upf_leaf_pfn(index[i]);
		unsigned long bucket = native >> FLUX_UPF_PT_INDEX_BITS;

		if (!native_pfns[bucket])
			native_pfns[bucket] =
				memblock_alloc(PAGE_SIZE, PAGE_SIZE);
		BUG_ON(native_pfns[bucket][native & (PTRS_PER_PTE - 1)]);
		native_pfns[bucket][native & (PTRS_PER_PTE - 1)] =
			(memory_start >> PAGE_SHIFT) + i;
	}
}

unsigned long flux_upf_data_pte(unsigned long pfn)
{
	const unsigned long *index = (const void *)FLUX_UPF_CATALOG_BASE;
	unsigned long slot = pfn - (memory_start >> PAGE_SHIFT);

	BUG_ON(slot >= upf_pool_pages);
	return READ_ONCE(index[slot]) &
	       (FLUX_UPF_PPN_MASK | _PAGE_MAXW | _PAGE_MAXX);
}

unsigned long flux_upf_data_pfn(unsigned long word)
{
	unsigned long native = flux_upf_leaf_pfn(word);
	unsigned long *bucket;
	unsigned long pfn = 0;
	unsigned int i;

	if (!native)
		return 0;
	bucket = native < native_pfn_limit ?
			 native_pfns[native >> FLUX_UPF_PT_INDEX_BITS] :
			 NULL;
	if (bucket)
		pfn = bucket[native & (PTRS_PER_PTE - 1)];
	if (pfn)
		return pfn;
	/* Immutable ABI pages are native resources outside the Flux buddy. */
	for (i = 0; i < FLUX_UPF_ABI_PAGES; i++) {
		if (native == abi_pfns[i])
			return ~0UL;
	}
	panic("UPF: unregistered PPN %lx", native);
}

void *flux_upf_table_address(unsigned long native_pte)
{
	unsigned long pfn = flux_upf_data_pfn(native_pte);

	BUG_ON(!pfn || pfn == ~0UL);
	return pfn_to_virt(pfn);
}

static const unsigned long *table_alias(const void *pointer)
{
	unsigned long offset = __pa(pointer) - memory_start;

	BUG_ON(offset >= upf_pool_pages * PAGE_SIZE);
	return (const void *)(FLUX_UPF_VIEW_BASE + offset);
}

static unsigned long directory_word(const void *table)
{
	return (flux_upf_data_pte(virt_to_pfn(table)) & FLUX_UPF_PPN_MASK) |
	       DIRECTORY_EMPTY | _PAGE_PRESENT;
}

/* Software mirrors retain Linux's native page-table shape and ownership. */
static void initialize_table(unsigned long *table, unsigned int level,
			     bool kernel)
{
	unsigned long word =
		level ? DIRECTORY_EMPTY :
			_PAGE_DATA_BASE |
				_PAGE_KEY(kernel ? FLUX_MPK_KERNEL_PKEY :
						   FLUX_MPK_APP_PKEY);
	unsigned int i;

	for (i = 0; i < PTRS_PER_PTE; i++)
		table[i] = word;
}

static void describe_table(void *table, struct mm_struct *mm,
			   unsigned long address, unsigned int level)
{
	struct ptdesc *pt = virt_to_ptdesc(table);

	pt->pt_mm = mm;
	pt->__page_mapping = address | level;
}

void __init flux_upf_init_boot_tables(void)
{
	unsigned int i;

	for (i = 0; i < BOOT_TABLES; i++) {
		unsigned long *table = boot_tables + i * PTRS_PER_PTE;
		unsigned long address;
		unsigned int level;

		if (!i) {
			level = FLUX_UPF_TABLE_LEVEL_ROOT;
			address = 0;
		} else if (i < 3) {
			level = i == 1 ? FLUX_UPF_TABLE_LEVEL_PMD :
					 FLUX_UPF_TABLE_LEVEL_PTE;
			address = (FLUX_RODATA_ADDR >>
				   FLUX_UPF_TABLE_SPAN_SHIFT(level))
				  << FLUX_UPF_TABLE_SPAN_SHIFT(level);
		} else {
			level = FLUX_UPF_TABLE_LEVEL_PMD;
			address = VMALLOC_START + (i - 3) * PGDIR_SIZE;
		}
		BUG_ON(!(level == FLUX_UPF_TABLE_LEVEL_PMD ?
				 pagetable_pmd_ctor(virt_to_ptdesc(table)) :
				 pagetable_pte_ctor(virt_to_ptdesc(table))));
		describe_table(table, &init_mm, address, level);
	}
}

void flux_upf_attach_cpu(void)
{
	struct flux_upf_attach attach = {
		.handler = (unsigned long)flux_uintr_handler,
		.scratch = (unsigned long)flux_riscv_gate(),
	};

	BUG_ON(flux_host_mm_upf_attach(&attach));
	BUG_ON(!is_power_of_2(attach.hart_bit) ||
	       (attach.hart_bit & ~hart_mask));
	/*
	 * Secondary CPUs attach before start_secondary installs their per-CPU
	 * base. The trusted entry already contains the logical CPU number.
	 */
	BUG_ON(flux_riscv_gate()->cpu >= NR_CPUS);
	WRITE_ONCE(cpu_hart_bits[flux_riscv_gate()->cpu], attach.hart_bit);
	atomic64_or(attach.hart_bit, &boot_space.visited_harts);
}

void __init flux_upf_bootmem_setup(unsigned long start, unsigned long bytes)
{
	struct flux_upf_setup setup = {
		.abi = FLUX_UPF_MM_ABI,
		.memory_start = start,
		.memory_bytes = bytes,
		.layout = {
			.managed_start = 0,
			.managed_end = FLUX_UPF_APP_END,
			.shared_start = VMALLOC_START,
			.shared_end = VMALLOC_END,
			.view_base = FLUX_UPF_VIEW_BASE,
			.catalog_base = FLUX_UPF_CATALOG_BASE,
			.bootstrap_base = FLUX_RODATA_ADDR,
			.bootstrap_pages = FLUX_UPF_ABI_PAGES,
			.runtime_key = FLUX_MPK_KERNEL_PKEY,
			.user_key = FLUX_MPK_APP_PKEY,
			.resource_permissions = 7,
		},
	};
	struct flux_upf_root bind = { .abi = FLUX_UPF_MM_ABI };
	unsigned long *middle;
	unsigned long *leaves;
	unsigned int i;
	int error;

	upf_pool_pages = bytes >> PAGE_SHIFT;
	boot_tables = memblock_alloc(BOOT_TABLES * PAGE_SIZE, PAGE_SIZE);
	error = flux_host_mm_upf_setup(&setup);
	if (error)
		panic("UPF: resource registration failed: %d", error);
	hart_mask = setup.hart_mask;
	build_native_index();
	initialize_table(boot_tables, FLUX_UPF_TABLE_LEVEL_ROOT, true);
	middle = boot_tables + PTRS_PER_PTE;
	leaves = middle + PTRS_PER_PTE;
	initialize_table(middle, FLUX_UPF_TABLE_LEVEL_PMD, false);
	initialize_table(leaves, FLUX_UPF_TABLE_LEVEL_PTE, false);
	boot_tables[FLUX_RODATA_ADDR >> PGDIR_SHIFT] = directory_word(middle);
	middle[(FLUX_RODATA_ADDR >> PMD_SHIFT) & (PTRS_PER_PMD - 1)] =
		directory_word(leaves);
	for (i = 0; i < FLUX_UPF_ABI_PAGES; i++) {
		abi_pfns[i] = flux_upf_leaf_pfn(setup.abi_pte[i]);
		leaves[((FLUX_RODATA_ADDR >> PAGE_SHIFT) & (PTRS_PER_PTE - 1)) +
		       i] = setup.abi_pte[i];
	}
	/*
	 * Shared kernel PMD seeds are small and permanent. Their PTE children
	 * are allocated only when vmalloc actually maps a page.
	 */
	for (i = 0; i < VMALLOC_ROOTS; i++) {
		unsigned long *table = boot_tables + (3 + i) * PTRS_PER_PTE;

		initialize_table(table, FLUX_UPF_TABLE_LEVEL_PMD, true);
		boot_tables[(VMALLOC_START >> PGDIR_SHIFT) + i] =
			directory_word(table);
	}
	boot_space.root = (pgd_t *)boot_tables;
	boot_space.bound = true;
	init_mm.context.upf = &boot_space;
	init_mm.pgd = boot_space.root;
	bind.root_index = ((__pa(boot_tables) - start) >> PAGE_SHIFT);
	BUG_ON(flux_host_mm_upf_root(&bind));
	flux_upf_attach_cpu();
	pr_info("UPF: kernel hardware tables, software bootstrap=%lu KiB, shared PMD mirrors=%lu\n",
		BOOT_TABLES * PAGE_SIZE >> 10, (unsigned long)VMALLOC_ROOTS);
}

struct page *flux_upf_alloc_table(struct mm_struct *mm, unsigned long address,
				  unsigned int level)
{
	struct page *page =
		alloc_page(GFP_KERNEL | (mm == &init_mm ? 0 : __GFP_ACCOUNT));
	struct ptdesc *pt;

	if (!page)
		return NULL;
	pt = page_ptdesc(page);
	if (!(level == FLUX_UPF_TABLE_LEVEL_PMD ? pagetable_pmd_ctor(pt) :
						  pagetable_pte_ctor(pt))) {
		__free_page(page);
		return NULL;
	}
	initialize_table(page_address(page), level, mm == &init_mm);
	/* Bootstrap mm shells borrow init_mm's root and its table lifetime. */
	describe_table(page_address(page),
		       mm->context.upf == &boot_space ? &init_mm : mm,
		       address, level);
	return page;
}

void flux_upf_table_dtor(struct page *page, unsigned int level)
{
	struct ptdesc *pt = page_ptdesc(page);
	unsigned long index = (page_to_phys(page) - memory_start) >> PAGE_SHIFT;
	struct flux_upf_table request = {
		.abi = FLUX_UPF_MM_ABI,
		.operation = level == FLUX_UPF_TABLE_LEVEL_ROOT ?
			FLUX_UPF_TABLE_DROP_ROOT : FLUX_UPF_TABLE_RELEASE,
		.root_index = index,
		.index = index,
	};

	if (level == FLUX_UPF_TABLE_LEVEL_ROOT ||
	    (pt->__page_mapping & TABLE_NATIVE_BOUND))
		BUG_ON(flux_host_mm_upf_table(&request));
	pt->pt_mm = NULL;
	pt->__page_mapping = 0;
	if (level == FLUX_UPF_TABLE_LEVEL_PMD)
		pagetable_pmd_dtor(pt);
	else
		pagetable_pte_dtor(pt);
}

void flux_upf_free_table(struct page *page, unsigned int level)
{
	flux_upf_table_dtor(page, level);
	__free_page(page);
}

struct flux_upf_leaf flux_upf_leaf_for_pointer(pte_t *pte)
{
	struct ptdesc *pt = virt_to_ptdesc(pte);
	unsigned long metadata = pt->__page_mapping;
	unsigned long address =
		(metadata & PAGE_MASK) +
		(((unsigned long)pte & ~PAGE_MASK) / sizeof(*pte)
		 << PAGE_SHIFT);

	BUG_ON(!PageTable(virt_to_page(pte)) ||
	       (metadata & 3) != FLUX_UPF_TABLE_LEVEL_PTE);
	return (struct flux_upf_leaf){
		.pte = table_alias(pte),
		.address = address,
		.proc_key = pt->pt_mm->context.proc_key,
		.shared = address >= VMALLOC_START && address < VMALLOC_END,
	};
}

/*
 * Directory words in resident RAM are software links only. Resolve the native
 * leaf by owning root and virtual range; no user-supplied PPN becomes a table.
 * The host completes directory retirement before an unlink returns.
 */
void flux_upf_store_directory(unsigned long *pointer, unsigned long value)
{
	struct ptdesc *pt = virt_to_ptdesc(pointer);
	unsigned int level = pt->__page_mapping & 3;
	unsigned long base =
		(pt->__page_mapping & PAGE_MASK) +
		(((unsigned long)pointer & ~PAGE_MASK) / sizeof(*pointer)
		 << (PAGE_SHIFT + level * FLUX_UPF_PT_INDEX_BITS));
	struct flux_upf_table request = {
		.abi = FLUX_UPF_MM_ABI,
		.root_index = (__pa(pt->pt_mm->pgd) - memory_start) >> PAGE_SHIFT,
		.address = base,
		.level = level - 1,
	};

	BUG_ON(!level || level > FLUX_UPF_TABLE_LEVEL_ROOT);
	if (!(value & _PAGE_PRESENT)) {
		if (!(READ_ONCE(*pointer) & _PAGE_PRESENT))
			return;
		request.operation = FLUX_UPF_TABLE_UNLINK;
		BUG_ON(flux_host_mm_upf_table(&request));
		WRITE_ONCE(*pointer, DIRECTORY_EMPTY);
	} else {
		void *child = flux_upf_table_address(value);
		struct ptdesc *child_pt = virt_to_ptdesc(child);

		BUG_ON(READ_ONCE(*pointer) & _PAGE_PRESENT);
		BUG_ON(!PageTable(virt_to_page(child)) ||
		       child_pt->pt_mm != pt->pt_mm ||
		       (child_pt->__page_mapping & 3) != level - 1);
		describe_table(child, pt->pt_mm, base, level - 1);
		/* Intermediate software links need no native allocation or alias. */
		if (level == FLUX_UPF_TABLE_LEVEL_PMD) {
			request.operation = FLUX_UPF_TABLE_BIND;
			request.index = (__pa(child) - memory_start) >> PAGE_SHIFT;
			const unsigned long *native = table_alias(child);
			unsigned long *mirror = child;
			unsigned int i;

			BUG_ON(flux_host_mm_upf_table(&request));
			for (i = 0; i < PTRS_PER_PTE; i++)
				WRITE_ONCE(mirror[i], READ_ONCE(native[i]));
			child_pt->__page_mapping |= TABLE_NATIVE_BOUND;
		}
		smp_wmb();
		WRITE_ONCE(*pointer, value);
	}
}

void flux_upf_populate(unsigned long *parent, void *child)
{
	flux_upf_store_directory(parent, directory_word(child));
}

void flux_upf_finish_bootstrap(void)
{
	WRITE_ONCE(runtime_ready, true);
}

static void reclaim_retired_spaces(void)
{
	struct flux_upf_space *space;
	struct flux_upf_space *next;
	unsigned long flags;
	LIST_HEAD(done);

	spin_lock_irqsave(&retired_lock, flags);
	list_for_each_entry_safe(space, next, &retired_spaces, retired)
		/* Native completion follows detachment and the final active ref. */
		if (smp_load_acquire(&space->ack) == space->key)
			list_move(&space->retired, &done);
	spin_unlock_irqrestore(&retired_lock, flags);
	list_for_each_entry_safe(space, next, &done, retired) {
		flux_upf_free_table(virt_to_page(space->root),
				    FLUX_UPF_TABLE_LEVEL_ROOT);
		kfree(space);
	}
}

pgd_t *pgd_alloc(struct mm_struct *mm)
{
	struct flux_upf_space *space;
	struct page *root;
	struct page *middle;
	struct page *leaves;
	unsigned long *pmd;
	unsigned long *pte;
	unsigned int i;

	if (!READ_ONCE(runtime_ready)) {
		mm->context.upf = &boot_space;
		mm->context.proc_key = 0;
		return boot_space.root;
	}
	/* dup_mm may have copied the source shell's bootstrap ownership. */
	mm->context.upf = NULL;
	reclaim_retired_spaces();
	space = kzalloc(sizeof(*space), GFP_KERNEL);
	if (!space)
		return NULL;
	root = flux_upf_alloc_table(mm, 0, FLUX_UPF_TABLE_LEVEL_ROOT);
	middle = flux_upf_alloc_table(mm, FLUX_RODATA_ADDR & PGDIR_MASK,
				      FLUX_UPF_TABLE_LEVEL_PMD);
	leaves = flux_upf_alloc_table(mm, FLUX_RODATA_ADDR & PMD_MASK,
				      FLUX_UPF_TABLE_LEVEL_PTE);
	if (!root || !middle || !leaves)
		goto fail;
	space->key = atomic_inc_return(&next_root_key);
	if (space->key <= 0)
		goto fail;
	space->root = page_address(root);
	pmd = page_address(middle);
	pte = page_address(leaves);
	/*
	 * Only the two resident ABI leaves are mandatory per root: 12 KiB.
	 * No application interval or full vmalloc leaf tree is prebuilt.
	 */
	pmd[(FLUX_RODATA_ADDR >> PMD_SHIFT) & (PTRS_PER_PMD - 1)] =
		directory_word(pte);
	((unsigned long *)space->root)[FLUX_RODATA_ADDR >> PGDIR_SHIFT] =
		directory_word(pmd);
	for (i = 0; i < FLUX_UPF_ABI_PAGES; i++)
		pte[((FLUX_RODATA_ADDR >> PAGE_SHIFT) & (PTRS_PER_PTE - 1)) + i] =
			boot_tables[2 * PTRS_PER_PTE +
				    ((FLUX_RODATA_ADDR >> PAGE_SHIFT) &
				     (PTRS_PER_PTE - 1)) +
				    i];
	for (i = VMALLOC_START >> PGDIR_SHIFT; i < VMALLOC_END >> PGDIR_SHIFT;
	     i++)
		space->root[i] = READ_ONCE(init_mm.pgd[i]);
	mm_inc_nr_pmds(mm);
	mm_inc_nr_ptes(mm);
	mm->context.upf = space;
	mm->context.proc_key = space->key;
	return space->root;
fail:
	if (leaves)
		flux_upf_free_table(leaves, FLUX_UPF_TABLE_LEVEL_PTE);
	if (middle)
		flux_upf_free_table(middle, FLUX_UPF_TABLE_LEVEL_PMD);
	if (root)
		flux_upf_free_table(root, FLUX_UPF_TABLE_LEVEL_ROOT);
	kfree(space);
	return NULL;
}

/*
 * Generic VMA teardown may leave the ABI branch, which has no Linux VMA.
 * Detach remaining private directories before releasing their table frames.
 * The top-level root remains quarantined until native retirement completes.
 */
void pgd_free(struct mm_struct *mm, pgd_t *pgd)
{
	struct flux_upf_space *space = mm->context.upf;
	unsigned int i;
	unsigned int j;
	unsigned long flags;

	if (!space || space == &boot_space)
		return;
	for (i = 0; i < FLUX_UPF_APP_END / PGDIR_SIZE; i++) {
		unsigned long address = (unsigned long)i << PGDIR_SHIFT;
		pmd_t *pmd;

		if ((address >= VMALLOC_START && address < VMALLOC_END) ||
		    !(pgd_val(pgd[i]) & _PAGE_PRESENT))
			continue;
		pmd = flux_upf_table_address(pgd_val(pgd[i]));
		for (j = 0; j < PTRS_PER_PMD; j++) {
			struct page *page;

			if (pmd_none(pmd[j]))
				continue;
			page = virt_to_page(
				flux_upf_table_address(pmd_val(pmd[j])));
			pmd_clear(&pmd[j]);
			flux_upf_free_table(page, FLUX_UPF_TABLE_LEVEL_PTE);
			mm_dec_nr_ptes(mm);
		}
		flux_upf_store_directory((unsigned long *)&pgd[i], 0);
		flux_upf_free_table(virt_to_page(pmd),
				    FLUX_UPF_TABLE_LEVEL_PMD);
		mm_dec_nr_pmds(mm);
	}
	mm->context.upf = NULL;
	if (!READ_ONCE(space->bound)) {
		flux_upf_free_table(virt_to_page(pgd),
				    FLUX_UPF_TABLE_LEVEL_ROOT);
		kfree(space);
		return;
	}
	spin_lock_irqsave(&retired_lock, flags);
	list_add_tail(&space->retired, &retired_spaces);
	spin_unlock_irqrestore(&retired_lock, flags);
}

/*
 * Read after PTE publication. A first entrant publishes its hart before
 * the native re-entry fence. Reading a mask before changing the PTE would
 * miss a CPU which entered and cached that old PTE in the intervening gap.
 */
u64 flux_upf_active_harts(void)
{
	struct flux_upf_space *space = raw_cpu_read(active_space);
	u64 mask;

	/* Pair with hart publication before the native destination fence. */
	smp_mb();
	mask = atomic64_read(&space->visited_harts);
	BUG_ON(!mask);
	return mask;
}

unsigned long flux_upf_hart_cpus(u64 harts)
{
	unsigned long cpus = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		if (READ_ONCE(cpu_hart_bits[cpu]) & harts)
			cpus |= BIT(cpu);
	}
	return cpus;
}

int flux_upf_switch_space(struct mm_struct *mm, int to, int from)
{
	struct flux_upf_space *space = to ? mm->context.upf : &boot_space;
	struct flux_upf_switch *request = this_cpu_ptr(&switch_request);
	struct flux_upf_space *old;
	unsigned long flags;
	int error;

	/* No outstanding ticket may cross an ASID change. */
	flux_upf_flush_lazy_mmu_mode();
	if (!(atomic64_read(&space->visited_harts) &
	      READ_ONCE(cpu_hart_bits[raw_smp_processor_id()])))
		atomic64_or(READ_ONCE(cpu_hart_bits[raw_smp_processor_id()]),
			    &space->visited_harts);
	/* Publish hart ownership before this CPU can execute the new root. */
	smp_mb();
	*request = (struct flux_upf_switch){
		.abi = FLUX_UPF_MM_ABI,
		.to = to,
		.from = from,
		.root_index = (__pa(space->root) - memory_start) >> PAGE_SHIFT,
		.bound_offset = to ? __pa(&space->bound) - memory_start : 0,
	};
	spin_lock_irqsave(&retired_lock, flags);
	list_for_each_entry(old, &retired_spaces, retired) {
		struct flux_upf_retire *retire;

		if (old->submitted)
			continue;
		retire = &request->retire[request->count++];
		retire->key = old->key;
		retire->ack_offset = __pa(&old->ack) - memory_start;
		old->submitted = true;
		if (request->count == FLUX_UPF_RETIRE_BATCH)
			break;
	}
	spin_unlock_irqrestore(&retired_lock, flags);
	error = flux_host_mm_upf_switch(request);
	if (error) {
		unsigned int i;

		spin_lock_irqsave(&retired_lock, flags);
		list_for_each_entry(old, &retired_spaces, retired)
			for (i = 0; i < request->count; i++)
				if (old->key == request->retire[i].key)
					old->submitted = false;
		spin_unlock_irqrestore(&retired_lock, flags);
		/*
		 * Writers may have observed our destination publication and
		 * omitted this CPU from the old root's shootdown. Before rolling
		 * back, discard every old translation; no app access precedes the
		 * caller's restored key publication.
		 */
		flux_upf_local_flush(FLUX_UPF_FLUSH_ALL);
		asm volatile("fence.i" ::: "memory");
		return error;
	}
	WRITE_ONCE(space->bound, true);
	raw_cpu_write(active_space, space);
	/* Code may have changed while this CPU was outside the root. */
	asm volatile("fence.i" ::: "memory");
	reclaim_retired_spaces();
	return 0;
}
