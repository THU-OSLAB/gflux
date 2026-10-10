// SPDX-License-Identifier: GPL-2.0
/* Opt-in buffered boot timings. Read after init; no per-initcall printk. */
#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <asm/boot_profile.h>
#include <asm/platform.h>

#define MAX_PHASES 64
#define MAX_CALLS 2048
struct boot_phase { const char *name; u64 tsc; };
struct boot_call { unsigned long fn; u64 start, end; int ret; };
static struct boot_phase phases[MAX_PHASES];
static struct boot_call calls[MAX_CALLS];
static atomic_t nr_phases = ATOMIC_INIT(0), nr_calls = ATOMIC_INIT(0);
static atomic64_t console_cycles = ATOMIC64_INIT(0);
static atomic64_t console_bytes = ATOMIC64_INIT(0);
static atomic64_t console_calls = ATOMIC64_INIT(0);
static u64 exec_end;

u64 gflux_boot_cycles(void)
{
	u32 lo, hi;
	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return ((u64)hi << 32) | lo;
}

void gflux_boot_mark(const char *name)
{
	int index = atomic_fetch_inc(&nr_phases);
	if (index < MAX_PHASES)
		phases[index] = (struct boot_phase) { name, gflux_boot_cycles() };
}

void gflux_boot_initcall(unsigned long fn, u64 start, u64 end, int ret)
{
	int index;
	if (READ_ONCE(exec_end))
		return;
	index = atomic_fetch_inc(&nr_calls);
	if (index < MAX_CALLS)
		calls[index] = (struct boot_call) { fn, start, end, ret };
}

void gflux_boot_console(u64 start, unsigned int bytes)
{
	if (READ_ONCE(exec_end))
		return;
	atomic64_add(gflux_boot_cycles() - start, &console_cycles);
	atomic64_add(bytes, &console_bytes);
	atomic64_inc(&console_calls);
}

void gflux_boot_exec_complete(void)
{
	gflux_boot_mark("exec.end");
	smp_store_release(&exec_end, gflux_boot_cycles());
}

static int boot_profile_show(struct seq_file *m, void *unused)
{
	int i, np = min(atomic_read(&nr_phases), MAX_PHASES);
	int nc = min(atomic_read(&nr_calls), MAX_CALLS);
	u64 end = smp_load_acquire(&exec_end);
	/* Boot callbacks have finished before publishing exec_end. */
	if (!end)
		return -EAGAIN;
	seq_printf(m, "SUMMARY instance=%lu tsc_hz=%llu exec_end=%llu console_cycles=%lld console_bytes=%lld console_calls=%lld phases=%d calls=%d dropped=%d\n",
		gflux_instance_id, gflux_tsc_hz, end,
		atomic64_read(&console_cycles), atomic64_read(&console_bytes),
		atomic64_read(&console_calls), np, nc,
		max(atomic_read(&nr_phases) - MAX_PHASES, 0) +
		max(atomic_read(&nr_calls) - MAX_CALLS, 0));
	for (i = 0; i < np; i++)
		seq_printf(m, "PHASE name=%s tsc=%llu\n", phases[i].name, phases[i].tsc);
	for (i = 0; i < nc; i++)
		seq_printf(m, "CALL name=%ps start=%llu end=%llu ret=%d\n",
			(void *)calls[i].fn, calls[i].start, calls[i].end, calls[i].ret);
	return 0;
}
static int __init boot_profile_init(void)
{
	return proc_create_single("gflux_boot_profile", 0400, NULL,
				  boot_profile_show) ? 0 : -ENOMEM;
}
fs_initcall(boot_profile_init);
