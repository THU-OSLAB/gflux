// SPDX-License-Identifier: GPL-2.0
/* Linux owns the loaded root. Only the IDT, hardware stack destinations
 * and PKRS change when passing between Linux and the guest.
 */
#include <linux/context_tracking.h>
#include <linux/file.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched/signal.h>
#include <linux/shmem_fs.h>
#include <linux/vmalloc.h>
#include <asm/fpu/api.h>
#include <asm/trap_pf.h>
#include <asm/trapnr.h>
#include <gflux/linux/layout.h>
#include "entry/detach.h"
#include "entry/idt.h"
#include "entry/pks.h"
#include "aspace.h"
#include "symbols.h"

DEFINE_PER_CPU(struct gflux_detach_cpu, gflux_detach_cpu);
struct desc_ptr gflux_linux_idt __ro_after_init;
struct desc_ptr gflux_execution_idt __ro_after_init;
/* Implicit reads of the IDT, GDT and TSS are subject to PKS. A separate
 * non-global K2 mapping holds only these descriptors. Never retag Linux
 * pages or change Linux's TSS stack pointers.
 */
struct execution_tables {
	struct desc_struct gdt[(GFLUX_RING2_DS >> 3) + 1];
	struct x86_hw_tss tss;
};

static struct page **table_pages;
static unsigned int table_count;
static gate_desc *execution_gates;

void gflux_detach_exit(void)
{
	if (execution_gates)
		vunmap(execution_gates);
	while (table_count)
		__free_page(table_pages[--table_count]);
	kfree(table_pages);
}

static int __init descriptor_pages(void)
{
	unsigned int n = 1 + DIV_ROUND_UP(nr_cpu_ids * sizeof(struct execution_tables), PAGE_SIZE);
	pgprot_t prot = __pgprot((pgprot_val(PAGE_KERNEL) & ~_PAGE_GLOBAL) |
				 GFLUX_KEY_SHARED_RO);

	table_pages = kcalloc(n, sizeof(*table_pages), GFP_KERNEL);
	if (!table_pages)
		return -ENOMEM;
	while (table_count < n) {
		struct page *page = alloc_page(GFP_KERNEL | __GFP_ZERO);

		if (!page)
			return -ENOMEM;
		table_pages[table_count++] = page;
	}
	execution_gates = vmap(table_pages, n, VM_MAP, prot);
	return execution_gates ? 0 : -ENOMEM;
}
struct gflux_detach_cpu *gflux_cpu_stacks[NR_CPUS] __ro_after_init;
static void (*restore_fpu)(void) __ro_after_init;

static_assert(sizeof(struct gflux_thread_state) <= ENTRY_SAVE_SP);
static_assert(ENTRY_SAVE_SP + 8 + sizeof(struct gflux_trap_frame) <= ENTRY_RSP0);
static_assert(ENTRY_RSP0 + 4 * ENTRY_IST_SIZE <= PAGE_SIZE);
static_assert(offsetof(struct gflux_detach_cpu, host_gs) == DT_HOST_GS);
static_assert(offsetof(struct gflux_detach_cpu, tss) == DT_TSS);
static_assert(offsetof(struct gflux_detach_cpu, ist) == DT_IST);
static_assert(offsetof(struct gflux_detach_cpu, sp0) == DT_SP0);
static_assert(offsetof(struct gflux_thread_state, host_sp) == ST_HOST_SP);
static_assert(offsetof(struct gflux_thread_state, kernel_sp) == ST_KERNEL_SP);
static_assert(offsetof(struct gflux_thread_state, in_app) == ST_IN_APP);
static_assert(offsetof(struct gflux_vcpu, irq) == VCPU_IRQ);
static_assert(offsetof(struct x86_hw_tss, ist) == DT_TSS_IST);
static_assert(sizeof(struct gflux_trap_frame) == TRAP_WORDS * 8);

int __init gflux_detach_init(void)
{
	gate_desc *call;
	int cpu, ret;

	ret = descriptor_pages();
	if (ret)
		return ret;
	call = execution_gates + GFLUX_DETACH_GATE;
	restore_fpu = (void *)gflux_lookup_symbol("switch_fpu_return");
	if (!restore_fpu)
		return -ENOENT;
	store_idt(&gflux_linux_idt);
	if (!gflux_linux_idt.address || gflux_linux_idt.size + 1 != PAGE_SIZE)
		return -EOPNOTSUPP;
	ret = gflux_build_idt(&gflux_linux_idt, execution_gates);
	if (ret)
		return ret;
	/* ia32_emulation=0 leaves this vector available. CPL3 cannot
	 * enter it, and Linux keeps its original gate outside execution.
	 */
	call->segment = __KERNEL_CS;
	call->bits.type = GATE_INTERRUPT;
	call->bits.dpl = 2;
	call->bits.ist = 0;
	call->bits.p = 1;
	gflux_execution_idt.address = (unsigned long)execution_gates;
	gflux_execution_idt.size = PAGE_SIZE - 1;
	for_each_possible_cpu(cpu)
		gflux_cpu_stacks[cpu] = per_cpu_ptr(&gflux_detach_cpu, cpu);
	return 0;
}

void gflux_detach_load(struct gflux_vcpu *vcpu)
{
	struct gflux_detach_cpu *cpu = this_cpu_ptr(&gflux_detach_cpu);
	struct x86_hw_tss *tss = &this_cpu_ptr(&cpu_tss_rw)->x86_tss;
	struct execution_tables *tables = (void *)((char *)execution_gates + PAGE_SIZE);
	struct execution_tables *table = tables + smp_processor_id();
	struct desc_struct *gdt = table->gdt;
	tss_desc tr;
	struct desc_struct cs = GDT_ENTRY_INIT(DESC_CODE64 | _DESC_DPL(2), 0, 0xfffff);
	struct desc_struct ds = GDT_ENTRY_INIT(DESC_DATA64 | _DESC_DPL(2), 0, 0xfffff);
	struct desc_ptr desc;

	asm volatile("rdgsbase %0" : "=r" (cpu->host_gs));
	cpu->vcpu = vcpu;
	cpu->state = vcpu->state;
	cpu->stack = vcpu->binding.stack;
	cpu->sp0 = tss->sp0;
	memcpy(cpu->ist, tss->ist, sizeof(cpu->ist));
	native_store_gdt(&cpu->gdt);
	memcpy(gdt, get_current_gdt_rw(), GDT_ENTRIES * sizeof(*gdt));
	cpu->tss = &table->tss;
	memcpy(cpu->tss, tss, sizeof(*tss));
	cpu->tss->io_bitmap_base = IO_BITMAP_OFFSET_INVALID;
	set_tssldt_descriptor(&tr, (unsigned long)cpu->tss, DESC_TSS, sizeof(*tss) - 1);
	write_gdt_entry(gdt, GDT_ENTRY_TSS, &tr, DESC_TSS);
	desc.address = (unsigned long)gdt;
	write_gdt_entry(gdt, GFLUX_RING2_CS >> 3, &cs, 0);
	write_gdt_entry(gdt, GFLUX_RING2_DS >> 3, &ds, 0);
	desc.size = ((GFLUX_RING2_DS >> 3) + 1) * sizeof(*gdt) - 1;
	native_load_gdt(&desc);
	asm volatile("ltr %w0" :: "q" (GDT_ENTRY_TSS * 8) : "memory");
}

void gflux_detach_unload(void)
{
	struct gflux_detach_cpu *cpu = this_cpu_ptr(&gflux_detach_cpu);

	struct desc_struct *gdt = get_current_gdt_rw();
	struct desc_ptr writable = cpu->gdt;
	tss_desc tr;

	/* LTR sets the busy bit. Restore through the writable alias before
	 * returning to the normal read-only Linux GDT.
	 */
	memcpy(&tr, &gdt[GDT_ENTRY_TSS], sizeof(tr));
	tr.type = DESC_TSS;
	write_gdt_entry(gdt, GDT_ENTRY_TSS, &tr, DESC_TSS);
	writable.address = (unsigned long)gdt;
	native_load_gdt(&writable);
	asm volatile("ltr %w0" :: "q" (GDT_ENTRY_TSS * 8) : "memory");
	native_load_gdt(&cpu->gdt);
	cpu->vcpu = NULL;
	cpu->state = NULL;
}

/* The sole U mapping above the application window is a stateless RX
 * return sequence. The two bytes preceding its entry support restart.
 */
extern const char gflux_landing_start[], gflux_landing_end[];

struct file *gflux_landing_create(void)
{
	struct file *file = shmem_file_setup("gflux-return", PAGE_SIZE, VM_NORESERVE);
	size_t len = gflux_landing_end - gflux_landing_start;
	loff_t pos = 0;
	ssize_t written;

	if (IS_ERR(file))
		return file;
	written = kernel_write(file, gflux_landing_start, len, &pos);
	if (written != len) {
		fput(file);
		return ERR_PTR(written < 0 ? written : -EIO);
	}
	return file;
}

/* Map the registered state page at a stable K1 address. Its unused tail
 * holds the hardware stacks. This alias cannot fault during entry.
 */
static int map_stack(struct page *page, unsigned long index)
{
	struct mm_struct *mm = current->mm;
	unsigned long va = DT_LANDING + (index + 1) * PAGE_SIZE;
	struct vm_area_struct *vma;
	unsigned long addr;
	int ret = -EINVAL;

	addr = vm_mmap(NULL, va, PAGE_SIZE, PROT_NONE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, 0);
	if (IS_ERR_VALUE(addr))
		return addr;
	mmap_write_lock(mm);
	vma = vma_lookup(mm, va);
	if (vma && vma->vm_start == va && vma->vm_end == va + PAGE_SIZE) {
		pgprot_t prot = __pgprot((pgprot_val(PAGE_KERNEL) & ~_PAGE_GLOBAL) |
					 GFLUX_KEY_GUEST);

		vm_flags_set(vma, VM_READ | VM_WRITE);
		vm_flags_clear(vma, VM_MAYEXEC);
		ret = remap_pfn_range(vma, va, page_to_pfn(page), PAGE_SIZE, prot);
	}
	mmap_write_unlock(mm);
	if (ret)
		vm_munmap(va, PAGE_SIZE);
	return ret;
}

int gflux_stack_register(struct gflux_vcpu *vcpu)
{
	struct gflux_mm_ctx *ctx = vcpu->ctx;
	unsigned long index = vcpu->state->cpu;
	struct page *page;
	struct gflux_aspace *aspace;
	int ret;

	if (index >= nr_cpu_ids)
		return -EINVAL;
	page = vcpu->page;
	get_page(page);
	mutex_lock(&ctx->runtime_lock);
	ret = xa_insert(&ctx->stacks, index, page, GFP_KERNEL);
	if (ret) {
		put_page(page);
		goto out;
	}
	vcpu->binding.stack = DT_LANDING + (index + 1) * PAGE_SIZE;
	list_for_each_entry(aspace, &ctx->live, runtime) {
		struct gflux_attachment a = {};

		gflux_mm_attach(&a, aspace->mm);
		ret = map_stack(page, index);
		gflux_mm_detach(&a);
		if (ret)
			break;
	}
out:
	mutex_unlock(&ctx->runtime_lock);
	return ret;
}

int gflux_landing_map(struct gflux_mm_ctx *ctx)
{
	struct page *page;
	unsigned long addr, index;
	int ret;

	addr = vm_mmap(ctx->landing, DT_LANDING, PAGE_SIZE, PROT_READ | PROT_EXEC,
		       MAP_PRIVATE | MAP_FIXED_NOREPLACE, 0);
	if (IS_ERR_VALUE(addr))
		return addr;
	xa_for_each(&ctx->stacks, index, page) {
		ret = map_stack(page, index);
		if (ret)
			return ret;
	}
	return 0;
}

int gflux_run(struct file *file)
{
	struct gflux_mm_ctx *ctx = file->private_data;
	struct gflux_vcpu *vcpu = gflux_current_vcpu(ctx);
	struct pt_regs *regs = task_pt_regs(current);
	int ret;

	if (!ctx->landing || !vcpu)
		return -EINVAL;
	if (!vcpu->aspace) {
		sigset_t blocked;

		/* Control signal handlers and TLS are only mapped in control_mm.
		 * The guest receives its control requests through signalfd.
		 */
		sigfillset(&blocked);
		sigprocmask(SIG_SETMASK, &blocked, &vcpu->binding.signals);
		ret = gflux_aspace_bind(file, vcpu->state->publish.aspace_id);
		if (ret || !vcpu->aspace) {
			sigprocmask(SIG_SETMASK, &vcpu->binding.signals, NULL);
			return ret ?: -EINVAL;
		}
		regs->ip = DT_RESUME;
		regs->sp = vcpu->state->host_sp;
	}
	ret = gflux_publish(vcpu);
	if (ret) {
		force_sig(SIGKILL);
		return ret;
	}
	vcpu->host_call.ip = 0;
	return 0;
}

int gflux_leave(struct file *file)
{
	struct gflux_mm_ctx *ctx = file->private_data;
	struct gflux_vcpu *vcpu = gflux_current_vcpu(ctx);
	struct pt_regs *regs = task_pt_regs(current);
	int ret;

	if (!ctx->landing || !vcpu || !vcpu->aspace)
		return -EINVAL;
	ret = gflux_aspace_bind(file, 0);
	if (ret)
		return ret;
	regs->ip = vcpu->host_call.ip;
	regs->sp = vcpu->host_call.sp;
	sigprocmask(SIG_SETMASK, &vcpu->binding.signals, NULL);
	return 0;
}

/* The host task may sleep on a missing RAM, image or vmalloc page.
 * Its notifier installs this CPU's descriptors again after migration.
 */
bool noinstr gflux_detach_trap(struct gflux_vcpu *vcpu, struct gflux_trap_frame *frame,
			       unsigned long address)
{
	struct gflux_guest_trap *trap = &frame->trap;
	struct gflux_kernel_fault *fault = &vcpu->state->fault;
	bool resume = false;

	lockdep_hardirqs_off(_RET_IP_);
	user_exit_irqoff();
	instrumentation_begin();
	trace_hardirqs_off_finish();
	local_irq_enable();
	if (trap->vector == X86_TRAP_PF && !(trap->error & X86_PF_PK) &&
	    ((address >= GFLUX_PHYS_BASE && address < GFLUX_IMAGE_END) ||
	     (address >= GFLUX_VMALLOC_START && address < GFLUX_VMALLOC_END))) {
		unsigned int flags = trap->error & X86_PF_WRITE ? FAULT_FLAG_WRITE : 0;
		bool unlocked = false;

		if (trap->error & X86_PF_INSTR)
			flags |= FAULT_FLAG_INSTRUCTION;
		mmap_read_lock(current->mm);
		resume = !fixup_user_fault(current->mm, address, flags, &unlocked);
		mmap_read_unlock(current->mm);
	}
	/* A fatal host signal can abort a sleepable fault. Hand back
	 * to Linux instead of recursively faulting in the guest fixup.
	 */
	if (fatal_signal_pending(current)) {
		resume = false;
		goto finish;
	}
	if (!resume && !fault->exit && fault->entry >= GFLUX_IMAGE_BASE &&
	    fault->entry < GFLUX_IMAGE_END) {
		memcpy(&fault->frame, frame->gprs, sizeof(frame->gprs));
		fault->frame.ip = trap->ip;
		fault->frame.sp = trap->sp;
		fault->frame.flags = trap->flags;
		fault->vector = trap->vector;
		fault->error = trap->error;
		fault->address = address;
		fault->exit = GFLUX_EXIT_KERNEL_EXCEPTION;
		trap->ip = fault->entry;
		trap->flags = X86_EFLAGS_FIXED | X86_EFLAGS_IF;
		resume = true;
	}
	if (!resume)
		pr_err_ratelimited("gflux_detach: guest exception %lu ip=%#lx va=%#lx err=%#lx\n",
				   trap->vector, trap->ip, address, trap->error);
finish:
	local_irq_disable();
	if (resume && test_thread_flag(TIF_NEED_FPU_LOAD))
		restore_fpu();
	trace_hardirqs_on_prepare();
	lockdep_hardirqs_on_prepare();
	instrumentation_end();
	user_enter_irqoff();
	lockdep_hardirqs_on(_RET_IP_);
	return resume;
}
