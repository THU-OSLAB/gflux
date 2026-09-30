/* SPDX-License-Identifier: GPL-2.0 */
/* Deliberately instrumented, NOT the unchanged AE performance program. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROUNDS 256
#define CHECK(x) do { if (!(x)) { perror(#x); exit(2); } } while (0)
static uint64_t ticks(void)
{
	unsigned int lo, hi;
	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return (uint64_t)hi << 32 | lo;
}

static void layout(void)
{
	FILE *file = fopen("/proc/self/smaps", "r");
	char line[512], permissions[5];
	unsigned long first, last, value, anon = 0, exec_anon = 0;
	unsigned int count = 0;
	int executable = 0;
	CHECK(file);
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "%lx-%lx %4s", &first, &last, permissions) == 3) {
			printf("FORK_MAP %s", line);
			count++; executable = permissions[2] == 'x';
		} else if (sscanf(line, "Anonymous: %lu kB", &value) == 1) {
			anon += value;
			if (executable) exec_anon += value;
		}
	}
	CHECK(!ferror(file) && !fclose(file));
	printf("FORK_LAYOUT vmas=%u anonymous_kb=%lu exec_anonymous_kb=%lu\n", count, anon, exec_anon);
}

int main(void)
{
	struct observation { uint64_t child_return; } *shared;
	/* Kernel snapshots rusage before copying to these buffers. These counts
	 * still include observer/user-library work; do not call them exact COWs
	 * inside the timed interval. Kernel probe phases provide a second view.
	 */
	struct rusage before, after, child_usage;
	uint64_t parent = 0, child = 0, lifetime = 0;
	unsigned long parent_faults = 0, child_faults = 0, major = 0;
	cpu_set_t allowed, one;
	int cpu, probe;
	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed));
	for (cpu = 0; cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &allowed); cpu++);
	CHECK(cpu < CPU_SETSIZE);
	CPU_ZERO(&one); CPU_SET(cpu, &one);
	CHECK(!sched_setaffinity(0, sizeof(one), &one));
	setvbuf(stdout, NULL, _IONBF, 0);
	shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(shared != MAP_FAILED);
	shared->child_return = 0;
	layout();
	CHECK(!getrusage(RUSAGE_SELF, &before));
	probe = open("/proc/gflux_mm_probe", O_RDWR | O_CLOEXEC);
	if (probe >= 0) CHECK(write(probe, "enable 1\n", 9) == 9);
	for (unsigned int i = 0; i < ROUNDS; i++) {
		int status;
		CHECK(!getrusage(RUSAGE_SELF, &before));
		uint64_t begin = ticks();
		pid_t pid = fork();
		uint64_t end = ticks();
		CHECK(pid >= 0);
		if (!pid) {
			shared->child_return = end - begin;
			_exit(0);
		}
		CHECK(!getrusage(RUSAGE_SELF, &after));
		parent += end - begin;
		parent_faults += after.ru_minflt - before.ru_minflt;
		CHECK(wait4(pid, &status, 0, &child_usage) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
		lifetime += ticks() - begin;
		child += shared->child_return;
		child_faults += child_usage.ru_minflt;
		major += child_usage.ru_majflt + after.ru_majflt - before.ru_majflt;
	}
	if (probe >= 0) CHECK(write(probe, "enable 0\n", 9) == 9);
	printf("FORK_DIAGNOSTIC rounds=%u parent_ticks=%"PRIu64" child_return_ticks=%"PRIu64
	       " lifetime_ticks=%"PRIu64" parent_minor=%lu child_minor=%lu major=%lu observers=1\n",
	       ROUNDS, parent, child, lifetime, parent_faults, child_faults, major);
	if (probe >= 0) {
		char buffer[4096];
		ssize_t n;
		CHECK(lseek(probe, 0, SEEK_SET) == 0);
		while ((n = read(probe, buffer, sizeof(buffer))) > 0)
			CHECK(fwrite(buffer, 1, n, stdout) == (size_t)n);
		CHECK(!n && !close(probe));
	}
	CHECK(!munmap(shared, 4096));
	return 0;
}
