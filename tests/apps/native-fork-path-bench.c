/* SPDX-License-Identifier: GPL-2.0 */
/* Parent fork-return window, matching AE Table 5's timed region. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"

#define ROUNDS 128
static int stats_fd = -1;
static unsigned int cpu_id;

static void fail(const char *what)
{
	fprintf(stderr, "[native-fork-bench] FAILED: %s errno=%d\n", what, errno);
	exit(2);
}
#define CHECK(condition, message) do { if (!(condition)) fail(message); } while (0)

static uint64_t ticks(void)
{
	unsigned int low, high;
	__asm__ volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
	return (uint64_t)high << 32 | low;
}

static void snapshot(struct gflux_path_snapshot *data)
{
	if (stats_fd < 0) return;
	CHECK(!ioctl(stats_fd, GFLUX_PATH_STATS_SNAPSHOT, data), "counter snapshot");
	CHECK(data->version == GFLUX_PATH_STATS_VERSION && data->cpu == cpu_id,
	      "counter version/CPU");
}

static int compare(const void *left, const void *right)
{
	uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
	return (a > b) - (a < b);
}

static void report_layout(void)
{
	FILE *file = fopen("/proc/self/smaps", "r");
	char line[512], permissions[5];
	unsigned long first, last, value, rss = 0, anon = 0, exec_rss = 0, exec_anon = 0;
	unsigned int vmas = 0;
	int executable = 0;

	CHECK(file, "open smaps");
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "%lx-%lx %4s", &first, &last, permissions) == 3) {
			vmas++;
			executable = permissions[2] == 'x';
		} else if (sscanf(line, "Rss: %lu kB", &value) == 1) {
			rss += value;
			if (executable) exec_rss += value;
		} else if (sscanf(line, "Anonymous: %lu kB", &value) == 1) {
			anon += value;
			if (executable) exec_anon += value;
		}
	}
	CHECK(!ferror(file) && !fclose(file), "read smaps");
	printf("FORK_LAYOUT vmas=%u rss_kb=%lu anonymous_kb=%lu exec_rss_kb=%lu exec_anonymous_kb=%lu\n",
		vmas, rss, anon, exec_rss, exec_anon);
}

int main(int argc, char **argv)
{
	struct gflux_path_snapshot before, after;
	uint64_t durations[ROUNDS], total[GFLUX_PATH_COUNTER_COUNT] = {};
	atomic_uint *child_started;
	cpu_set_t allowed, pinned;
	unsigned int i, index, child_before_snapshot = 0;
	const char *label = argc > 1 ? argv[1] : "native";
	const char *mode = getenv("GFLUX_FORK_CHILD_BLOCK");
	int child_block = mode && !strcmp(mode, "1");
	const char *probe_mode = getenv("GFLUX_FORK_MM_PROBE");
	const char *pages_mode = getenv("GFLUX_FORK_ANON_PAGES");
	int probe_fd = -1;

	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed), "affinity query");
	for (cpu_id = 0; cpu_id < CPU_SETSIZE && !CPU_ISSET(cpu_id, &allowed); cpu_id++);
	CHECK(cpu_id < CPU_SETSIZE, "allowed CPU");
	CPU_ZERO(&pinned); CPU_SET(cpu_id, &pinned);
	CHECK(!sched_setaffinity(0, sizeof(pinned), &pinned), "pin CPU");
	stats_fd = open("/proc/gflux_path_stats", O_RDONLY | O_CLOEXEC);
	if (argc > 2 && !strcmp(argv[2], "require-stats")) CHECK(stats_fd >= 0, "required counters");
	child_started = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
	                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(child_started != MAP_FAILED, "shared child-start flag");
	atomic_store(child_started, 0);
	if (pages_mode) {
		char *end;
		unsigned long pages = strtoul(pages_mode, &end, 10);

		CHECK(*pages_mode && !*end && pages <= 4096, "anonymous-page control");
		if (pages) {
			volatile unsigned char *extra = mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			CHECK(extra != MAP_FAILED, "allocate anonymous-page control");
			CHECK(!madvise((void *)extra, pages * 4096, MADV_NOHUGEPAGE), "base-page control");
			for (unsigned long page = 0; page < pages; page++) extra[page * 4096] = 0x42;
			CHECK(!mprotect((void *)extra, pages * 4096, PROT_READ), "read-only page control");
			/* Keep populated read-only anonymous backing alive across all forks.
			 * This models PTE-copy work, not executable/rewrite semantics.
			 */
		}
		printf("FORK_WORKLOAD extra_anon_pages=%lu\n", pages);
	}
	if (getenv("GFLUX_FORK_LAYOUT")) report_layout();
	if (probe_mode && !strcmp(probe_mode, "1")) {
		probe_fd = open("/proc/gflux_mm_probe", O_RDWR | O_CLOEXEC);
		CHECK(probe_fd >= 0, "open MM phase probe");
		CHECK(write(probe_fd, "enable 1\n", 9) == 9, "enable MM phase probe");
	}
	for (i = 0; i < ROUNDS; i++) {
		pid_t child;
		int status;
		int ready[2] = {-1, -1};
		char token = 1;
		uint64_t begin, end;
		if (child_block) CHECK(!pipe2(ready, O_CLOEXEC), "child barrier pipe");
		atomic_store_explicit(child_started, 0, memory_order_release);
		snapshot(&before);
		begin = ticks();
		child = fork();
		end = ticks();
		CHECK(child >= 0, "fork");
		if (!child) {
			atomic_store_explicit(child_started, 1, memory_order_release);
			if (child_block) {
				close(ready[1]);
				if (read(ready[0], &token, 1) != 1) _exit(2);
				close(ready[0]);
			}
			_exit(0);
		}
		snapshot(&after);
		child_before_snapshot += atomic_load_explicit(child_started, memory_order_acquire) != 0;
		durations[i] = end - begin;
		if (stats_fd >= 0) {
			for (index = 0; index < GFLUX_PATH_COUNTER_COUNT; index++) {
				CHECK(after.counters[index] >= before.counters[index], "monotonic counters");
				total[index] += after.counters[index] - before.counters[index];
			}
			CHECK(after.counters[GFLUX_PATH_SYSCALLS] > before.counters[GFLUX_PATH_SYSCALLS],
			      "observer syscall");
			total[GFLUX_PATH_SYSCALLS]--; /* after-snapshot observation, outside timing */
		}
		if (child_block) {
			close(ready[0]);
			CHECK(write(ready[1], &token, 1) == 1, "release child");
			close(ready[1]);
		}
		CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
		      "child exit");
	}
	if (probe_fd >= 0)
		CHECK(write(probe_fd, "enable 0\n", 9) == 9, "disable MM phase probe");
	qsort(durations, ROUNDS, sizeof(durations[0]), compare);
	printf("FORKBENCH label=%s samples=%u cpu=%u counted=%u child_block=%d"
	       " child_before_snapshot=%u min=%" PRIu64
	       " median=%" PRIu64 " p95=%" PRIu64 " max=%" PRIu64,
	       label, ROUNDS, cpu_id, stats_fd >= 0, child_block, child_before_snapshot,
	       durations[0], durations[ROUNDS / 2],
	       durations[(ROUNDS - 1) * 95 / 100], durations[ROUNDS - 1]);
	if (stats_fd >= 0)
		printf(" syscalls=%" PRIu64 " resume=%" PRIu64 " exceptions=%" PRIu64
		       " notifications=%" PRIu64 " fences=%" PRIu64 " switches=%" PRIu64
		       " tlb_ipis=%" PRIu64 " notify_ipis=%" PRIu64 " polls=%" PRIu64
		       " faults=%" PRIu64 " all_flushes=%" PRIu64,
		       total[GFLUX_PATH_SYSCALLS], total[GFLUX_PATH_CONTEXT_RESUME],
		       total[GFLUX_PATH_EXCEPTIONS], total[GFLUX_PATH_NOTIFICATIONS],
		       total[GFLUX_PATH_MM_FENCES], total[GFLUX_PATH_MM_SWITCHES],
		       total[GFLUX_PATH_TLB_IPIS], total[GFLUX_PATH_NOTIFY_IPIS],
		       total[GFLUX_PATH_NOTIFY_POLLS], total[GFLUX_PATH_PAGE_FAULTS],
		       total[GFLUX_PATH_TLB_ALL_FLUSHES]);
	putchar('\n');
	puts("[native-fork-bench] passed: parent_return_samples=128");
	if (probe_fd >= 0) {
		char buffer[4096];
		ssize_t bytes;
		CHECK(lseek(probe_fd, 0, SEEK_SET) == 0, "rewind MM phase probe");
		while ((bytes = read(probe_fd, buffer, sizeof(buffer))) > 0)
			CHECK(fwrite(buffer, 1, bytes, stdout) == (size_t)bytes, "report MM phases");
		CHECK(bytes == 0 && !close(probe_fd), "read/close MM phase probe");
	}
	return 0;
}
