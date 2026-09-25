/* SPDX-License-Identifier: GPL-2.0 */
/* Same-mm threads versus independent-mm processes, with fixed physical CPUs. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_WORKERS 16
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d %s errno=%d\n", __func__, __LINE__, #x, errno); _exit(2); } } while (0)
struct result {
	atomic_uint ready, done;
	uint64_t begin, end, median, p95;
} __attribute__((aligned(64)));
struct control {
	atomic_uint go, finish;
	struct result results[MAX_WORKERS];
	atomic_uint filler_ready[MAX_WORKERS];
};
static struct control *control;
static unsigned int workers, rounds, touch_pages;
static int cpus[MAX_WORKERS];
static int probe_fd = -1;

static void expired(int signal) { (void)signal; _exit(124); }
static uint64_t ticks(void)
{
	unsigned int lo, hi;
	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return ((uint64_t)hi << 32) | lo;
}
static void wait_flag(atomic_uint *flag)
{
	while (!atomic_load_explicit(flag, memory_order_acquire)) asm volatile("pause");
}
static int compare(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return (x > y) - (x < y);
}
static void *worker(void *argument)
{
	unsigned int id = (uintptr_t)argument;
	struct result *result = &control->results[id];
	cpu_set_t affinity;
	CPU_ZERO(&affinity); CPU_SET(cpus[id], &affinity);
	CHECK(!sched_setaffinity(0, sizeof(affinity), &affinity));
	volatile unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(page != MAP_FAILED);
	*page = 0x42;
	volatile unsigned char *warm = NULL;
	uint64_t checksum = 0;
	if (touch_pages) {
		warm = mmap(NULL, touch_pages * 4096UL, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		CHECK(warm != MAP_FAILED);
		CHECK(!madvise((void *)warm, touch_pages * 4096UL, MADV_NOHUGEPAGE));
		for (unsigned int i = 0; i < touch_pages; i++)
			warm[i * 4096UL + (i & 63) * 64] = 0x42;
	}
	uint64_t *samples = malloc(2 * rounds * sizeof(*samples));
	CHECK(samples);
	/* Populate result storage before timing; no sorting during a peer run. */
	memset(samples, 0xff, 2 * rounds * sizeof(*samples));
	CHECK(!mprotect((void *)page, 4096, PROT_READ));
	CHECK(!mprotect((void *)page, 4096, PROT_READ | PROT_WRITE));
	atomic_store_explicit(&result->ready, 1, memory_order_release);
	if (!id) {
		for (unsigned int i = 0; i < workers; i++) wait_flag(&control->results[i].ready);
		if (probe_fd >= 0) CHECK(write(probe_fd, "enable 1\n", 9) == 9);
		atomic_store_explicit(&control->go, 1, memory_order_release);
	} else wait_flag(&control->go);
	result->begin = ticks();
	for (unsigned int i = 0; i < 2 * rounds; i++) {
		uint64_t begin = ticks();
		CHECK(!mprotect((void *)page, 4096, (i & 1) ? PROT_READ | PROT_WRITE : PROT_READ));
		samples[i] = ticks() - begin;
		/* Keep syscall latency separate; aggregate throughput includes the
		 * application translation-refill work after each protection change.
		 */
		for (unsigned int j = 0; j < touch_pages; j++) {
			unsigned int slot = (j * 73) & (touch_pages - 1);
			checksum += warm[slot * 4096UL + (slot & 63) * 64];
		}
	}
	result->end = ticks();
	CHECK(*page == 0x42);
	CHECK(checksum == (uint64_t)2 * rounds * touch_pages * 0x42);
	atomic_store_explicit(&result->done, 1, memory_order_release);
	for (unsigned int i = 0; i < workers; i++) wait_flag(&control->results[i].done);
	if (!id) {
		if (probe_fd >= 0) CHECK(write(probe_fd, "enable 0\n", 9) == 9);
		atomic_store_explicit(&control->finish, 1, memory_order_release);
	} else wait_flag(&control->finish);
	qsort(samples, 2 * rounds, sizeof(*samples), compare);
	result->median = samples[rounds];
	result->p95 = samples[(2 * rounds - 1) * 95 / 100];
	free(samples);
	CHECK(!munmap((void *)page, 4096));
	if (warm) CHECK(!munmap((void *)warm, touch_pages * 4096UL));
	return NULL;
}

int main(int argc, char **argv)
{
	int fillers = 0;
	CHECK(argc >= 4 && argc <= 7 && (!strcmp(argv[1], "threads") || !strcmp(argv[1], "processes")));
	for (int i = 4; i < argc; i++) {
		if (!strcmp(argv[i], "probe")) {
			probe_fd = open("/proc/gflux_mm_probe", O_RDWR | O_CLOEXEC);
			CHECK(probe_fd >= 0);
		} else if (!strncmp(argv[i], "touch=", 6)) {
			touch_pages = strtoul(argv[i] + 6, NULL, 10);
			CHECK(touch_pages && touch_pages <= 1024 && !(touch_pages & (touch_pages - 1)));
		} else { CHECK(!strcmp(argv[i], "fillers")); fillers = 1; }
	}
	workers = strtoul(argv[2], NULL, 10);
	rounds = strtoul(argv[3], NULL, 10);
	CHECK(workers >= 1 && workers <= MAX_WORKERS && rounds >= 1 && rounds <= 65536);
	CHECK(signal(SIGALRM, expired) != SIG_ERR);
	alarm(45);
	control = mmap(NULL, sizeof(*control), PROT_READ | PROT_WRITE,
		MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(control != MAP_FAILED);
	memset(control, 0, sizeof(*control));
	cpu_set_t allowed;
	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed));
	unsigned int found = 0;
	for (int cpu = 0; cpu < CPU_SETSIZE && found < MAX_WORKERS; cpu++)
		if (CPU_ISSET(cpu, &allowed)) cpus[found++] = cpu;
	CHECK(found >= workers);
	pthread_t threads[MAX_WORKERS];
	pid_t children[MAX_WORKERS], parent = getpid();
	unsigned int occupied = fillers ? found : workers;
	/* Idle CPUs can retain a borrowed benchmark mm. Explicit, independent
	 * filler mms keep unused CPUs resident elsewhere until timing ends.
	 * This control consumes extra cores and must be reported, not hidden.
	 */
	for (unsigned int i = workers; i < occupied; i++) {
		children[i] = fork();
		CHECK(children[i] >= 0);
		if (!children[i]) {
			CHECK(!prctl(PR_SET_PDEATHSIG, SIGKILL));
			if (getppid() != parent) _exit(2);
			cpu_set_t mask;
			CPU_ZERO(&mask); CPU_SET(cpus[i], &mask);
			CHECK(!sched_setaffinity(0, sizeof(mask), &mask));
			atomic_store_explicit(&control->filler_ready[i], 1, memory_order_release);
			wait_flag(&control->finish);
			_exit(0);
		}
	}
	for (unsigned int i = workers; i < occupied; i++) wait_flag(&control->filler_ready[i]);
	int processes = !strcmp(argv[1], "processes");
	for (unsigned int i = 1; i < workers; i++) {
		if (processes) {
			children[i] = fork();
			CHECK(children[i] >= 0);
			if (!children[i]) {
				CHECK(!prctl(PR_SET_PDEATHSIG, SIGKILL));
				if (getppid() != parent) _exit(2);
				worker((void *)(uintptr_t)i);
				_exit(0);
			}
		} else CHECK(!pthread_create(&threads[i], NULL, worker, (void *)(uintptr_t)i));
	}
	worker(NULL);
	for (unsigned int i = 1; i < workers; i++) {
		if (processes) {
			int status;
			CHECK(waitpid(children[i], &status, 0) == children[i] &&
			      WIFEXITED(status) && !WEXITSTATUS(status));
		} else CHECK(!pthread_join(threads[i], NULL));
	}
	for (unsigned int i = workers; i < occupied; i++) {
		int status;
		CHECK(waitpid(children[i], &status, 0) == children[i] &&
		      WIFEXITED(status) && !WEXITSTATUS(status));
	}
	uint64_t first = UINT64_MAX, last = 0;
	for (unsigned int i = 0; i < workers; i++) {
		struct result *r = &control->results[i];
		if (r->begin < first) first = r->begin;
		if (r->end > last) last = r->end;
		printf("LOCKWORKER mode=%s worker=%u cpu=%d median=%" PRIu64 " p95=%" PRIu64 "\n",
			argv[1], i, cpus[i], r->median, r->p95);
	}
	printf("LOCKBENCH mode=%s workers=%u fillers=%u touch_pages=%u calls=%u elapsed_ticks=%" PRIu64 "\n",
		argv[1], workers, occupied - workers, touch_pages, 2 * rounds * workers, last - first);
	if (probe_fd >= 0) {
		char buffer[1024];
		ssize_t size;
		CHECK(lseek(probe_fd, 0, SEEK_SET) == 0);
		while ((size = read(probe_fd, buffer, sizeof(buffer))) > 0)
			CHECK(fwrite(buffer, 1, size, stdout) == (size_t)size);
		CHECK(!size && !close(probe_fd));
	}
	CHECK(!munmap(control, sizeof(*control)));
	return 0;
}
