/* SPDX-License-Identifier: GPL-2.0 */
/* Time one faulting store, not fork, libc, signal delivery or waitpid. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef COW_PATH_COUNTS
#include <sys/ioctl.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"
#endif
#if defined(COW_PATH_COUNTS) && defined(COW_PATH_MM_PROBE)
#error Select one diagnostic observer, never combine their timing overhead.
#endif

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d errno=%d: %s\n", __LINE__, errno, #c); exit(2); } } while (0)
static uint64_t store_ticks(unsigned long *page)
{
	uint64_t ticks;
	/* Keep the start timestamp in a register across the fault. No timed
	 * stack write, syscall or second potentially faulting data access.
	 */
	asm volatile("lfence; rdtsc; shl $32, %%rdx; or %%rdx, %%rax; mov %%rax, %%r8; "
		"movq $2, (%%rdi); lfence; rdtsc; shl $32, %%rdx; or %%rdx, %%rax; sub %%r8, %%rax"
		: "=a"(ticks) : "D"(page) : "rdx", "r8", "cc", "memory");
	return ticks;
}
static uint64_t pfn(int fd, const void *page)
{
	uint64_t entry;
	CHECK(pread(fd, &entry, 8, ((uintptr_t)page / 4096) * 8) == 8);
	CHECK(entry & (1ULL << 63));
	return entry & ((1ULL << 55) - 1);
}
static int compare(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return (x > y) - (x < y);
}
int main(int argc, char **argv)
{
	cpu_set_t allowed, one;
	unsigned int rounds, verified = 0;
	int ready[2], release[2], status, reuse, cpu, pagemap;
	char byte;
	uint64_t *samples, *warm;
	unsigned long *page;
#ifdef COW_PATH_MM_PROBE
	int probe = open("/proc/gflux_mm_probe", O_RDWR);
	CHECK(probe >= 0);
#endif
#ifdef COW_PATH_COUNTS
	struct gflux_path_snapshot *snap;
	uint64_t counters[GFLUX_PATH_COUNTER_COUNT] = {0};
	int counts = open("/proc/gflux_path_stats", O_RDONLY);
	CHECK(counts >= 0);
	snap = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(snap != MAP_FAILED);
	memset(snap, 0, 4096);
#endif

	CHECK(argc == 3 && (!strcmp(argv[1], "copy") || !strcmp(argv[1], "reuse")));
	reuse = !strcmp(argv[1], "reuse");
	rounds = strtoul(argv[2], NULL, 10);
	CHECK(rounds >= 32 && rounds <= 8192);
	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed));
	for (cpu = 0; cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &allowed); cpu++);
	CHECK(cpu < CPU_SETSIZE);
	CPU_ZERO(&one); CPU_SET(cpu, &one);
	CHECK(!sched_setaffinity(0, sizeof(one), &one));
	samples = mmap(NULL, 2 * rounds * sizeof(*samples), PROT_READ | PROT_WRITE,
		MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(samples != MAP_FAILED);
	warm = samples + rounds;
#ifdef COW_PATH_MM_PROBE
	/* Do not include the sample buffer's first touch in the MM window. */
	memset(samples, 0, 2 * rounds * sizeof(*samples));
#endif
	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(page != MAP_FAILED);
	CHECK(!madvise(page, 4096, MADV_NOHUGEPAGE));
	pagemap = open("/proc/self/pagemap", O_RDONLY);
	CHECK(pagemap >= 0 && !pipe(ready) && !pipe(release));
	for (unsigned int i = 0; i < rounds; i++) {
		*page = 1;
		pid_t child = fork();
		CHECK(child >= 0);
		if (!child) {
			if (reuse) CHECK(!munmap(page, 4096));
			CHECK(write(ready[1], "R", 1) == 1);
			CHECK(read(release[0], &byte, 1) == 1);
			if (!reuse) CHECK(*page == 1);
			_exit(0);
		}
		CHECK(read(ready[0], &byte, 1) == 1);
		uint64_t before = pfn(pagemap, page);
#ifdef COW_PATH_MM_PROBE
		CHECK(write(probe, "enable 1", 8) == 8);
#endif
#ifdef COW_PATH_COUNTS
		CHECK(!ioctl(counts, GFLUX_PATH_STATS_SNAPSHOT, &snap[0]));
#endif
		samples[i] = store_ticks(page);
		warm[i] = store_ticks(page);
#ifdef COW_PATH_MM_PROBE
		CHECK(write(probe, "enable 0", 8) == 8);
#endif
#ifdef COW_PATH_COUNTS
		CHECK(!ioctl(counts, GFLUX_PATH_STATS_SNAPSHOT, &snap[1]));
		CHECK(snap[0].cpu == snap[1].cpu);
		for (unsigned int j = 0; j < GFLUX_PATH_COUNTER_COUNT; j++)
			counters[j] += snap[1].counters[j] - snap[0].counters[j];
		counters[GFLUX_PATH_SYSCALLS]--; /* The second snapshot's observer gate. */
#endif
		uint64_t after = pfn(pagemap, page);
		CHECK(before && after); /* Fail explicitly if PFNs are restricted. */
		CHECK(reuse ? before == after : before != after);
		verified++;
		CHECK(*page == 2 && write(release[1], "G", 1) == 1);
		CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
	}
	qsort(samples, rounds, sizeof(*samples), compare);
	qsort(warm, rounds, sizeof(*warm), compare);
	printf("COW_PATH mode=%s samples=%u pfn_verified=%u median=%"PRIu64" p95=%"PRIu64
	       " minimum=%"PRIu64" warm_median=%"PRIu64" unit=tsc_ticks\n",
	       argv[1], rounds, verified, samples[rounds/2], samples[(rounds-1)*95/100],
	       samples[0], warm[rounds/2]);
#ifdef COW_PATH_COUNTS
	printf("COW_COUNTS mode=%s samples=%u pf=%"PRIu64" resume=%"PRIu64" fence=%"PRIu64
	       " syscalls=%"PRIu64" notify=%"PRIu64" poll=%"PRIu64" observers_subtracted=1\n",
	       argv[1], rounds, counters[GFLUX_PATH_PAGE_FAULTS], counters[GFLUX_PATH_CONTEXT_RESUME],
	       counters[GFLUX_PATH_MM_FENCES], counters[GFLUX_PATH_SYSCALLS],
	       counters[GFLUX_PATH_NOTIFICATIONS], counters[GFLUX_PATH_NOTIFY_POLLS]);
	printf("COW_TLB mode=%s switches=%"PRIu64" ipis=%"PRIu64
	       " cr3_flushes=%"PRIu64" all_flushes=%"PRIu64"\n",
	       argv[1], counters[GFLUX_PATH_MM_SWITCHES], counters[GFLUX_PATH_TLB_IPIS],
	       counters[GFLUX_PATH_CR3_FLUSHES], counters[GFLUX_PATH_TLB_ALL_FLUSHES]);
#endif

#ifdef COW_PATH_MM_PROBE
	char buffer[4096];
	ssize_t bytes;
	CHECK(lseek(probe, 0, SEEK_SET) == 0);
	while ((bytes = read(probe, buffer, sizeof(buffer))) > 0)
		CHECK(fwrite(buffer, 1, bytes, stdout) == (size_t)bytes);
	CHECK(!bytes && !close(probe));
#endif
	CHECK(!munmap(page, 4096) && !munmap(samples, 2 * rounds * sizeof(*samples)));
	CHECK(!close(pagemap));
	return 0;
}
