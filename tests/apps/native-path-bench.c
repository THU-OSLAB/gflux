/* SPDX-License-Identifier: GPL-2.0 */
/* Application-origin faults and MM syscalls. Never execute Flux libc on host. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"

#define PAGE_BYTES 4096UL
#define TABLE_SPAN (2UL * 1024 * 1024)
#define PAGES 256U
#define ROUNDS 16U
#define SAMPLES (PAGES * ROUNDS)

struct sample {
	uint64_t ticks;
	uint64_t counters[GFLUX_PATH_COUNTER_COUNT];
	int quiet;
};
static int stats_fd = -1;
static unsigned int pinned_cpu;
static uint64_t tsc_hz;

static void failed(const char *what)
{
	fprintf(stderr, "[native-bench] FAILED: %s errno=%d\n", what, errno);
	exit(2);
}
#define CHECK(c, message) do { if (!(c)) failed(message); } while (0)

static inline uint64_t ticks(void)
{
	unsigned int low, high;
	__asm__ volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
	return (uint64_t)high << 32 | low;
}

static void snapshot(struct gflux_path_snapshot *value)
{
	if (stats_fd < 0) {
		memset(value, 0, sizeof(*value));
		return;
	}
	CHECK(!ioctl(stats_fd, GFLUX_PATH_STATS_SNAPSHOT, value), "path counter snapshot");
	CHECK(value->version == GFLUX_PATH_STATS_VERSION && value->cpu == pinned_cpu, "snapshot CPU/version");
	tsc_hz = value->tsc_hz;
}

static void record(struct sample *sample, uint64_t elapsed,
		   const struct gflux_path_snapshot *before,
		   const struct gflux_path_snapshot *after)
{
	unsigned int i;
	sample->ticks = elapsed;
	sample->quiet = 0;
	if (stats_fd < 0) return;
	for (i = 0; i < GFLUX_PATH_COUNTER_COUNT; i++) {
		CHECK(after->counters[i] >= before->counters[i], "monotonic counters");
		sample->counters[i] = after->counters[i] - before->counters[i];
	}
	/* before includes its own observation; the delta includes exactly the
	 * after observation's syscall gate. Neither ioctl is inside TSC timing.
	 */
	CHECK(sample->counters[GFLUX_PATH_SYSCALLS] >= 1, "observer syscall accounting");
	sample->counters[GFLUX_PATH_SYSCALLS]--;
	/* Quiet means no unrelated work, not a particular return mechanism.
	 * Fault frames normally carry RF, so exact restoration can legitimately
	 * require CONTEXT_RESUME. Count and time that gate instead of rejecting
	 * the sample or mistaking it for an asynchronous interruption.
	 */
	sample->quiet = sample->counters[GFLUX_PATH_SYSCALLS] ==
		sample->counters[GFLUX_PATH_CONTEXT_RESUME] &&
		!sample->counters[GFLUX_PATH_MM_FENCES] &&
		!sample->counters[GFLUX_PATH_MM_SWITCHES] &&
		!sample->counters[GFLUX_PATH_NOTIFICATIONS] &&
		!sample->counters[GFLUX_PATH_NOTIFY_IPIS] &&
		!sample->counters[GFLUX_PATH_NOTIFY_POLLS] &&
		!sample->counters[GFLUX_PATH_NOTIFY_SENDS] &&
		!sample->counters[GFLUX_PATH_NOTIFY_RETURNS] &&
		!sample->counters[GFLUX_PATH_TLB_IPIS] &&
		sample->counters[GFLUX_PATH_EXCEPTIONS] == sample->counters[GFLUX_PATH_PAGE_FAULTS];
}

static int compare(const void *first, const void *second)
{
	uint64_t a = *(const uint64_t *)first, b = *(const uint64_t *)second;
	return (a > b) - (a < b);
}

static void report(const char *label, const char *operation, const struct sample *samples,
		   unsigned int count, int selection)
{
	uint64_t *times = calloc(count, sizeof(*times));
	uint64_t total[GFLUX_PATH_COUNTER_COUNT] = {}, sum = 0;
	unsigned int i, c, used = 0;
	CHECK(times, "report storage");
	for (i = 0; i < count; i++) {
		if (selection >= 0 && samples[i].quiet != selection) continue;
		times[used++] = samples[i].ticks;
		sum += samples[i].ticks;
		for (c = 0; c < GFLUX_PATH_COUNTER_COUNT; c++) total[c] += samples[i].counters[c];
	}
	if (!used) { free(times); return; }
	qsort(times, used, sizeof(*times), compare);
	printf("BENCH label=%s op=%s class=%s samples=%u cpu=%u counted=%u tsc_hz=%" PRIu64
	       " min=%" PRIu64 " median=%" PRIu64 " p95=%" PRIu64 " max=%" PRIu64 " mean=%" PRIu64,
	       label, operation, selection < 0 ? "all" : selection ? "quiet-window" : "eventful-window",
	       used, pinned_cpu, stats_fd >= 0, tsc_hz, times[0], times[used / 2],
	       times[(used - 1) * 95 / 100], times[used - 1], sum / used);
	if (stats_fd >= 0) {
		static const char *const names[GFLUX_PATH_COUNTER_COUNT] = {
			"syscalls", "resume", "exceptions", "notifications", "fences", "switches",
			"tlb_ipis", "notify_ipis", "polls", "faults", "timer_syscalls", "pcid_hits",
			"cr3_flushes", "all_flushes", "notify_sends", "notify_returns"
		};
		for (c = 0; c < GFLUX_PATH_COUNTER_COUNT; c++) printf(" %s=%" PRIu64, names[c], total[c]);
	}
	putchar('\n');
	free(times);
}

int main(int argc, char **argv)
{
	struct sample *faults = calloc(SAMPLES, sizeof(*faults));
	struct sample *warm = calloc(SAMPLES, sizeof(*warm));
	struct sample protect[ROUNDS] = {}, unprotect[ROUNDS] = {}, unmap[ROUNDS] = {};
	struct gflux_path_snapshot before = {}, after = {};
	cpu_set_t allowed, chosen;
	unsigned int cpu, round, page, index = 0, quiet = 0;
	const char *label = argc > 1 ? argv[1] : "native";

	CHECK(faults && warm && sysconf(_SC_PAGESIZE) == PAGE_BYTES, "benchmark allocation/page size");
	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed), "CPU affinity query");
	pinned_cpu = CPU_SETSIZE;
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) if (CPU_ISSET(cpu, &allowed)) { pinned_cpu = cpu; break; }
	CHECK(pinned_cpu < CPU_SETSIZE, "available CPU");
	CPU_ZERO(&chosen); CPU_SET(pinned_cpu, &chosen);
	CHECK(!sched_setaffinity(0, sizeof(chosen), &chosen), "pin benchmark CPU");
	stats_fd = open("/proc/gflux_path_stats", O_RDONLY | O_CLOEXEC);
	if (argc > 2 && !strcmp(argv[2], "require-stats")) CHECK(stats_fd >= 0, "required path counters");
	/* Populate observer/results storage before collecting samples. */
	memset(faults, 0xff, SAMPLES * sizeof(*faults));
	memset(warm, 0xff, SAMPLES * sizeof(*warm));
	memset(faults, 0, SAMPLES * sizeof(*faults));
	memset(warm, 0, SAMPLES * sizeof(*warm));
	snapshot(&before); snapshot(&after);
	for (round = 0; round < ROUNDS; round++) {
		void *mapping = mmap(NULL, 2 * TABLE_SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		volatile unsigned char *base;
		uint64_t begin, end;
		CHECK(mapping != MAP_FAILED, "anonymous mapping");
		CHECK(!madvise(mapping, 2 * TABLE_SPAN, MADV_NOHUGEPAGE), "disable THP for 4K measurement");
		base = (void *)(((uintptr_t)mapping + TABLE_SPAN - 1) & ~(TABLE_SPAN - 1));
		base[0] = 1; /* Allocate leaf table, not any of the measured data pages. */
		for (page = 1; page <= PAGES; page++, index++) {
			snapshot(&before);
			begin = ticks(); base[page * PAGE_BYTES] = (unsigned char)page; end = ticks();
			snapshot(&after);
			record(&faults[index], end - begin, &before, &after);
			if (stats_fd >= 0) {
				CHECK(faults[index].counters[GFLUX_PATH_PAGE_FAULTS] == 1, "one application fault per sample");
				quiet += faults[index].quiet;
			}
			snapshot(&before);
			begin = ticks(); base[page * PAGE_BYTES] = (unsigned char)page; end = ticks();
			snapshot(&after);
			record(&warm[index], end - begin, &before, &after);
		}
		snapshot(&before); begin = ticks();
		CHECK(!mprotect((void *)base, (PAGES + 1) * PAGE_BYTES, PROT_READ), "read-only protection");
		end = ticks(); snapshot(&after); record(&protect[round], end - begin, &before, &after);
		snapshot(&before); begin = ticks();
		CHECK(!mprotect((void *)base, (PAGES + 1) * PAGE_BYTES, PROT_READ | PROT_WRITE), "writable protection");
		end = ticks(); snapshot(&after); record(&unprotect[round], end - begin, &before, &after);
		snapshot(&before); begin = ticks();
		CHECK(!munmap(mapping, 2 * TABLE_SPAN), "mapping teardown");
		end = ticks(); snapshot(&after); record(&unmap[round], end - begin, &before, &after);
	}
	CHECK(stats_fd < 0 || quiet > 0, "uninterrupted application fault samples");
	report(label, "anon-write-fault", faults, SAMPLES, -1);
	if (stats_fd >= 0) {
		report(label, "anon-write-fault", faults, SAMPLES, 1);
		report(label, "anon-write-fault", faults, SAMPLES, 0);
	}
	report(label, "warm-write", warm, SAMPLES, -1);
	report(label, "mprotect-ro-257pages", protect, ROUNDS, -1);
	report(label, "mprotect-rw-257pages", unprotect, ROUNDS, -1);
	report(label, "unmap-4MiB", unmap, ROUNDS, -1);
	puts("[native-bench] passed: application_faults=4096 baseline_writes=4096 mm_lifecycle=16");
	return 0;
}
