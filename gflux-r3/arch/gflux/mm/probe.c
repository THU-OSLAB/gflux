// SPDX-License-Identifier: GPL-2.0
/* Optional cumulative MM phase timings. Never compiled into timing images. */
#include <linux/capability.h>
#include <linux/init.h>
#include <linux/percpu.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/sort.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>

#include <asm/mm_probe.h>

#include <uapi/gflux/exception.h>

bool gflux_mm_probe_enabled __read_mostly;
/* Diagnostic window owner. Enable only after the previous window quiesces;
 * keep the numeric ID on disable so already-started spans can finish.
 */
static pid_t probe_owner;
static pid_t mmap_owner;
static DEFINE_PER_CPU(u64, copied_ptes);
/* Bounded first-fork geometry, counted only (no per-link timestamps).
 * Read after the measured worker has quiesced, like copied_ptes.
 */
struct mm_geometry {
	u64 allocations[5], links[5], forks;
	unsigned int count;
	struct { unsigned long address; unsigned int level; } first[32];
};
static DEFINE_PER_CPU(struct mm_geometry, geometry);
static DEFINE_PER_CPU(const void *, return_regs);
static DEFINE_PER_CPU(u64, return_stamp);
#define FORK_SAMPLES 128
#define FORK_PHASES (GFLUX_MM_PHASE_COUNT - GFLUX_MM_FORK_WAIT)
struct mm_phase_count { u64 calls, ticks, maximum; };
struct mm_probe_cpu {
	raw_spinlock_t lock;
	struct mm_phase_count phase[GFLUX_MM_PHASE_COUNT];
	u64 small_fences, large_fences, max_pages;
	u64 fork_samples[FORK_PHASES][FORK_SAMPLES];
};
static DEFINE_PER_CPU_SHARED_ALIGNED(struct mm_probe_cpu, mm_probe) = {
	.lock = __RAW_SPIN_LOCK_UNLOCKED(mm_probe.lock),
};
static const char *const phase_names[GFLUX_MM_PHASE_COUNT] = {
	[GFLUX_MM_PROTECT] = "mprotect_body",
	[GFLUX_MM_REWRITE_WAIT] = "rewrite_wait",
	[GFLUX_MM_REWRITE_HELD] = "rewrite_held",
	[GFLUX_MM_R0_FENCE] = "r0_fence_roundtrip",
	[GFLUX_MM_FORK_WAIT] = "fork_rewrite_wait",
	[GFLUX_MM_FORK_MMAP] = "fork_mmap",
	[GFLUX_MM_FORK_UACCESS] = "fork_uaccess_init",
	[GFLUX_MM_FORK_REGISTER] = "fork_root_register",
	[GFLUX_MM_FORK_REWRITE] = "fork_rewrite_copy",
	[GFLUX_MM_FORK_RETURN] = "fork_return_alloc",
	[GFLUX_MM_FORK_RUNTIME] = "fork_runtime_prepare",
	[GFLUX_MM_FORK_PTE] = "fork_pte_admit",
	[GFLUX_MM_PARENT_EXEC_FAULT] = "parent_exec_fault_body",
	[GFLUX_MM_PARENT_WP_FAULT] = "parent_write_protect_fault_body",
	[GFLUX_MM_PARENT_OTHER_FAULT] = "parent_other_fault_body",
	[GFLUX_MM_CHILD_EXEC_FAULT] = "child_exec_fault_body",
	[GFLUX_MM_CHILD_WP_FAULT] = "child_write_protect_fault_body",
	[GFLUX_MM_CHILD_OTHER_FAULT] = "child_other_fault_body",
	[GFLUX_MM_PARENT_PT_ALLOC] = "parent_pt_allocate",
	[GFLUX_MM_PARENT_PT_LINK] = "parent_pt_link",
	[GFLUX_MM_PARENT_PT_RELOCATE] = "parent_pt_relocate_scan",
	[GFLUX_MM_RUNTIME_LOCK] = "runtime_mmap_lock",
	[GFLUX_MM_RUNTIME_PAGE] = "runtime_page_allocate",
	[GFLUX_MM_RUNTIME_VMA] = "runtime_vma_install",
	[GFLUX_MM_RUNTIME_PTE] = "runtime_pte_insert",
	[GFLUX_MM_PARENT_FENCE] = "parent_fence_roundtrip",
	[GFLUX_MM_DUP_FENCE] = "dup_mmap_fence_roundtrip",
	[GFLUX_MM_DUP_PT_ALLOC] = "dup_mmap_pt_allocate",
	[GFLUX_MM_DUP_PT_LINK] = "dup_mmap_pt_link",
	[GFLUX_MM_DUP_VMA] = "dup_vma_descriptor",
	[GFLUX_MM_DUP_POLICY] = "dup_vma_policy",
	[GFLUX_MM_DUP_UFFD] = "dup_vma_uffd",
	[GFLUX_MM_DUP_ANON] = "dup_anon_vma",
	[GFLUX_MM_DUP_FILE] = "dup_file_interval",
	[GFLUX_MM_DUP_TREE] = "dup_maple_insert",
	[GFLUX_MM_DUP_PAGES] = "dup_copy_page_range",
	[GFLUX_MM_PARENT_WP_ENTRY] = "parent_wp_r3_entry",
	[GFLUX_MM_PARENT_WP_RESOLVE] = "parent_wp_mm_resolve",
	[GFLUX_MM_PARENT_WP_EXIT] = "parent_wp_r3_exit",
	[GFLUX_MM_PARENT_WP_RETURN_R0] = "parent_wp_prepare_r0_return",
	[GFLUX_MM_PARENT_WP_RETURN_LOCAL] = "parent_wp_prepare_local_return",
};

static void mm_probe_add(struct mm_probe_cpu *cpu, enum gflux_mm_phase phase, u64 elapsed)
{
	struct mm_phase_count *count;

	count = &cpu->phase[phase];
	if (phase >= GFLUX_MM_FORK_WAIT && count->calls < FORK_SAMPLES)
		cpu->fork_samples[phase - GFLUX_MM_FORK_WAIT][count->calls] = elapsed;
	count->calls++;
	count->ticks += elapsed;
	count->maximum = max(count->maximum, elapsed);
}

static void mm_probe_record(enum gflux_mm_phase phase, u64 start, u64 pages)
{
	struct mm_probe_cpu *cpu;
	unsigned long flags;
	u64 elapsed;
	bool parent, in_mmap;

	if (!start)
		return;
	elapsed = gflux_mm_probe_clock() - start;
	parent = task_pid_nr(current) == READ_ONCE(probe_owner);
	in_mmap = parent && task_pid_nr(current) == READ_ONCE(mmap_owner);
	preempt_disable_notrace();
	cpu = raw_cpu_ptr(&mm_probe);
	raw_spin_lock_irqsave(&cpu->lock, flags);
	mm_probe_add(cpu, phase, elapsed);
	if (phase == GFLUX_MM_R0_FENCE) {
		if (pages <= 16) cpu->small_fences++;
		else cpu->large_fences++;
		cpu->max_pages = max(cpu->max_pages, pages);
		if (parent) mm_probe_add(cpu, GFLUX_MM_PARENT_FENCE, elapsed);
		if (in_mmap) mm_probe_add(cpu, GFLUX_MM_DUP_FENCE, elapsed);
	}
	if (in_mmap && phase == GFLUX_MM_PARENT_PT_ALLOC)
		mm_probe_add(cpu, GFLUX_MM_DUP_PT_ALLOC, elapsed);
	if (in_mmap && phase == GFLUX_MM_PARENT_PT_LINK)
		mm_probe_add(cpu, GFLUX_MM_DUP_PT_LINK, elapsed);
	raw_spin_unlock_irqrestore(&cpu->lock, flags);
	preempt_enable_no_resched_notrace();
}

void gflux_mm_probe_end(enum gflux_mm_phase phase, u64 start)
{
	mm_probe_record(phase, start, 0);
}

u64 gflux_mm_probe_parent_begin(void)
{
	return READ_ONCE(gflux_mm_probe_enabled) && task_pid_nr(current) == READ_ONCE(probe_owner) ?
		gflux_mm_probe_clock() : 0;
}

bool gflux_mm_probe_cow_selected(bool user, unsigned long error)
{
	return user && READ_ONCE(gflux_mm_probe_enabled) &&
		task_pid_nr(current) == READ_ONCE(probe_owner) &&
		(error & (GFLUX_PF_PRESENT | GFLUX_PF_WRITE | GFLUX_PF_PKEY | GFLUX_PF_INSTRUCTION)) ==
		(GFLUX_PF_PRESENT | GFLUX_PF_WRITE);
}

/* Arm only in the IRQ-off final return interval. The exact frame identity
 * prevents a nested exception/return from consuming the outer sample.
 */
void gflux_mm_probe_return_arm(const void *regs)
{
	this_cpu_write(return_regs, regs);
	this_cpu_write(return_stamp, gflux_mm_probe_clock());
}

void gflux_mm_probe_return_end(const void *regs, bool r0)
{
	u64 stamp;

	if (this_cpu_read(return_regs) != regs)
		return;
	stamp = this_cpu_read(return_stamp);
	this_cpu_write(return_regs, NULL);
	gflux_mm_probe_end(r0 ? GFLUX_MM_PARENT_WP_RETURN_R0 : GFLUX_MM_PARENT_WP_RETURN_LOCAL, stamp);
}

void gflux_mm_probe_mmap_enter(void)
{
	if (READ_ONCE(gflux_mm_probe_enabled) && task_pid_nr(current) == READ_ONCE(probe_owner))
		WRITE_ONCE(mmap_owner, task_pid_nr(current));
}

void gflux_mm_probe_mmap_leave(void)
{
	if (task_pid_nr(current) == READ_ONCE(mmap_owner)) {
		preempt_disable();
		this_cpu_inc(geometry.forks);
		preempt_enable();
		WRITE_ONCE(mmap_owner, 0);
	}
}

void gflux_mm_probe_table_alloc(unsigned int level)
{
	if (READ_ONCE(gflux_mm_probe_enabled) && task_pid_nr(current) == READ_ONCE(probe_owner)) {
		preempt_disable();
		raw_cpu_ptr(&geometry)->allocations[level]++;
		preempt_enable();
	}
}

void gflux_mm_probe_table_link(unsigned int level, unsigned long address)
{
	struct mm_geometry *state;

	/* Caller holds the PT pool lock and has disabled preemption. */
	if (!READ_ONCE(gflux_mm_probe_enabled) || task_pid_nr(current) != READ_ONCE(mmap_owner))
		return;
	state = raw_cpu_ptr(&geometry);
	state->links[level]++;
	if (!state->forks && state->count < ARRAY_SIZE(state->first)) {
		state->first[state->count].address = address;
		state->first[state->count++].level = level;
	}
}

void gflux_mm_probe_copy_pte(void)
{
	/* Count only; no per-PTE clock/lock. The source PTL pins this task to its
	 * CPU; use the single-instruction local increment. Readers use READ_ONCE
	 * and obtain exact totals after the measured window is quiescent.
	 */
	if (READ_ONCE(gflux_mm_probe_enabled) && task_pid_nr(current) == READ_ONCE(mmap_owner))
		this_cpu_inc(copied_ptes);
}

void gflux_mm_probe_fault_end(u64 stamp, bool user, unsigned long error)
{
	enum gflux_mm_phase phase;
	pid_t owner = READ_ONCE(probe_owner);
	bool parent;

	if (!stamp || !user)
		return;
	parent = task_pid_nr(current) == owner;
	if (!parent && task_ppid_nr(current) != owner)
		return;
	if (error & GFLUX_PF_INSTRUCTION)
		phase = parent ? GFLUX_MM_PARENT_EXEC_FAULT : GFLUX_MM_CHILD_EXEC_FAULT;
	else if ((error & (GFLUX_PF_PRESENT | GFLUX_PF_WRITE | GFLUX_PF_PKEY)) ==
		 (GFLUX_PF_PRESENT | GFLUX_PF_WRITE))
		phase = parent ? GFLUX_MM_PARENT_WP_FAULT : GFLUX_MM_CHILD_WP_FAULT;
	else
		phase = parent ? GFLUX_MM_PARENT_OTHER_FAULT : GFLUX_MM_CHILD_OTHER_FAULT;
	mm_probe_record(phase, stamp, 0);
}

void gflux_mm_probe_fence_end(u64 stamp, unsigned long start, unsigned long end)
{
	mm_probe_record(GFLUX_MM_R0_FENCE, stamp, (end - start) >> PAGE_SHIFT);
}

static int compare_ticks(const void *left, const void *right)
{
	u64 a = *(const u64 *)left, b = *(const u64 *)right;

	return (a > b) - (a < b);
}

static int mm_probe_show(struct seq_file *seq, void *unused)
{
	unsigned int cpu, phase;

	seq_printf(seq, "MM_PROBE enabled=%u cumulative=1 unit=tsc_ticks\n",
		READ_ONCE(gflux_mm_probe_enabled));
	for_each_possible_cpu(cpu) {
		struct mm_probe_cpu *state = &per_cpu(mm_probe, cpu);
		struct mm_geometry *geo = &per_cpu(geometry, cpu);
		struct mm_phase_count snapshot[GFLUX_MM_PHASE_COUNT];
		unsigned long flags;
		u64 small, large, pages;

		seq_printf(seq, "MM_COPY cpu=%u ptes=%llu\n", cpu, READ_ONCE(per_cpu(copied_ptes, cpu)));
		for (phase = 1; phase <= 4; phase++)
			seq_printf(seq, "MM_TABLE cpu=%u level=%u allocations=%llu links=%llu\n",
				cpu, phase, READ_ONCE(geo->allocations[phase]), READ_ONCE(geo->links[phase]));
		for (phase = 0; phase < min_t(unsigned int, READ_ONCE(geo->count), ARRAY_SIZE(geo->first)); phase++)
			seq_printf(seq, "MM_FIRST_LINK cpu=%u child_level=%u address=%lx\n",
				cpu, geo->first[phase].level, geo->first[phase].address);
		raw_spin_lock_irqsave(&state->lock, flags);
		memcpy(snapshot, state->phase, sizeof(snapshot));
		small = state->small_fences;
		large = state->large_fences;
		pages = state->max_pages;
		raw_spin_unlock_irqrestore(&state->lock, flags);
		seq_printf(seq, "MM_RANGE cpu=%u small_1_16=%llu large=%llu max_pages=%llu\n",
			cpu, small, large, pages);
		for (phase = 0; phase < GFLUX_MM_PHASE_COUNT; phase++)
			seq_printf(seq, "MM_PHASE cpu=%u phase=%s calls=%llu ticks=%llu max=%llu\n",
				cpu, phase_names[phase], snapshot[phase].calls,
				snapshot[phase].ticks, snapshot[phase].maximum);
		for (phase = GFLUX_MM_FORK_WAIT; phase < GFLUX_MM_PHASE_COUNT; phase++) {
			u64 samples[FORK_SAMPLES];
			unsigned int count = min_t(u64, snapshot[phase].calls, FORK_SAMPLES);

			if (!count)
				continue;
			raw_spin_lock_irqsave(&state->lock, flags);
			memcpy(samples, state->fork_samples[phase - GFLUX_MM_FORK_WAIT],
			       count * sizeof(*samples));
			raw_spin_unlock_irqrestore(&state->lock, flags);
			sort(samples, count, sizeof(*samples), compare_ticks, NULL);
			seq_printf(seq, "MM_FORK cpu=%u phase=%s first_samples=%u median=%llu p95=%llu max=%llu\n",
				cpu, phase_names[phase], count, samples[count / 2],
				samples[(count - 1) * 95 / 100], samples[count - 1]);
		}
	}
	return 0;
}

static ssize_t mm_probe_write(struct file *file, const char __user *buffer,
		size_t size, loff_t *offset)
{
	char command[16];

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!size || size >= sizeof(command))
		return -EINVAL;
	if (copy_from_user(command, buffer, size))
		return -EFAULT;
	command[size] = 0;
	if (sysfs_streq(command, "enable 1")) {
		WRITE_ONCE(probe_owner, task_pid_nr(current));
		WRITE_ONCE(gflux_mm_probe_enabled, true);
	} else if (sysfs_streq(command, "enable 0"))
		WRITE_ONCE(gflux_mm_probe_enabled, false);
	else
		return -EINVAL;
	/* Do not reset live counters. Disable prevents new spans; in-flight
	 * spans still complete. Read after quiescing the measured workload.
	 */
	return size;
}

static int mm_probe_open(struct inode *inode, struct file *file)
{
	return single_open(file, mm_probe_show, NULL);
}
static const struct proc_ops mm_probe_ops = {
	.proc_open = mm_probe_open, .proc_read = seq_read, .proc_write = mm_probe_write,
	.proc_lseek = seq_lseek, .proc_release = single_release,
};
static int __init mm_probe_init(void)
{
	return proc_create("gflux_mm_probe", 0600, NULL, &mm_probe_ops) ? 0 : -ENOMEM;
}
late_initcall(mm_probe_init);
