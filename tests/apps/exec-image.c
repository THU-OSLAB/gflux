/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/memfd.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s errno=%d\n", __func__, __LINE__, #c, errno); _exit(2); } } while (0)
#define PAGE 4096UL
#define ROUNDS 64
static const unsigned char original[] = {0xb8, SYS_getpid, 0, 0, 0, 0x0f, 0x05, 0xc3};
static const unsigned char answer42[] = {0xb8, 42, 0, 0, 0, 0xc3};
static int expected_image;

static uint64_t ticks(void)
{
	unsigned int lo, hi;
	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return (uint64_t)hi << 32 | lo;
}

static void timeout_handler(int signal) { (void)signal; _exit(124); }

static int source_file(unsigned int pages, int sealed)
{
	unsigned char block[PAGE];
	int fd = syscall(SYS_memfd_create, "gflux-image-source", MFD_CLOEXEC | MFD_ALLOW_SEALING);

	CHECK(fd >= 0);
	memset(block, 0x90, sizeof(block));
	memcpy(block, original, sizeof(original));
	/* Nonzero file offset exercises VMA split/COW anonymous-rmap indices. */
	for (unsigned int i = 0; i <= pages; i++)
		CHECK(write(fd, block, sizeof(block)) == sizeof(block));
	if (sealed)
		CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
	return fd;
}

static int image_mapping(const void *pointer)
{
	FILE *maps = fopen("/proc/self/maps", "r");
	char line[512];
	unsigned long first, last, address = (unsigned long)pointer;
	int found = -1;

	CHECK(maps);
	while (fgets(line, sizeof(line), maps))
		if (sscanf(line, "%lx-%lx", &first, &last) == 2 && address >= first && address < last) {
			found = strstr(line, "gflux-exec-image") != NULL;
			break;
		}
	CHECK(!fclose(maps) && found >= 0);
	return found;
}

static unsigned char *map_code(int fd, unsigned int pages)
{
	unsigned char *code = mmap(NULL, pages * PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, PAGE);

	CHECK(code != MAP_FAILED);
	return code;
}

static long invoke(unsigned char *code) { return ((long (*)(void))code)(); }
static void reap(pid_t child)
{
	int result;
	CHECK(waitpid(child, &result, 0) == child && WIFEXITED(result) && !WEXITSTATUS(result));
}

static void basic(void)
{
	int fd = source_file(3, 1), ready[2], proceed[2];
	unsigned char *code = map_code(fd, 3), bytes[sizeof(original)];
	char token;

	CHECK(image_mapping(code) == expected_image);
	for (unsigned int i = 0; i < 3; i++) CHECK(invoke(code + i * PAGE) == getpid());
	CHECK(!pipe(ready) && !pipe(proceed));
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		close(ready[0]); close(proceed[1]);
		CHECK(invoke(code + PAGE) == getpid());
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_WRITE));
		CHECK(!image_mapping(code + PAGE));
		CHECK(!memcmp(code + PAGE, original, sizeof(original)));
		memcpy(code + PAGE, answer42, sizeof(answer42));
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_EXEC));
		CHECK(invoke(code + PAGE) == 42);
		CHECK(write(ready[1], "r", 1) == 1);
		CHECK(read(proceed[0], &token, 1) == 1);
		/* Parent discarded its records and first mapping; ours remain live. */
		CHECK(invoke(code) == getpid() && invoke(code + 2 * PAGE) == getpid());
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_WRITE));
		CHECK(!madvise(code + PAGE, PAGE, MADV_DONTNEED));
		CHECK(!memcmp(code + PAGE, original, sizeof(original)));
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_EXEC));
		CHECK(invoke(code + PAGE) == getpid());
		_exit(0);
	}
	close(ready[1]); close(proceed[0]);
	CHECK(read(ready[0], &token, 1) == 1);
	CHECK(invoke(code + PAGE) == getpid());
	CHECK(!munmap(code, PAGE));
	CHECK(write(proceed[1], "g", 1) == 1);
	reap(child);
	CHECK(pread(fd, bytes, sizeof(bytes), 2 * PAGE) == sizeof(bytes));
	CHECK(!memcmp(bytes, original, sizeof(bytes)));
	CHECK(ftruncate(fd, PAGE) == -1 && errno == EPERM);
	CHECK(!munmap(code + PAGE, 2 * PAGE));
	CHECK(!close(fd));
	puts("IMAGE_TEST basic passed: fork=1 parent_child_cow=1 private_records=1 source_refault=1 offsets=1 seals=1");
}

static void mutable_file(void)
{
	int fd = source_file(1, 0);
	unsigned char *code = map_code(fd, 1);

	CHECK(!image_mapping(code));
	CHECK(invoke(code) == getpid());
	CHECK(!ftruncate(fd, 0) && !ftruncate(fd, 2 * PAGE));
	CHECK(pwrite(fd, answer42, sizeof(answer42), PAGE) == sizeof(answer42));
	CHECK(invoke(code) == 42);
	CHECK(!munmap(code, PAGE) && !close(fd));
	puts("IMAGE_TEST mutable passed: fallback=1 truncate_refault=1");
}

static void closed_source(void)
{
	int fd = source_file(1, 1), proceed[2];
	unsigned char *code = map_code(fd, 1);
	char token;

	CHECK(image_mapping(code) == expected_image && !close(fd));
	CHECK(!pipe(proceed));
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		close(proceed[1]);
		CHECK(read(proceed[0], &token, 1) == 1);
		CHECK(invoke(code) == getpid());
		CHECK(!mprotect(code, PAGE, PROT_READ | PROT_WRITE));
		CHECK(!memcmp(code, original, sizeof(original)));
		memcpy(code, answer42, sizeof(answer42));
		CHECK(!mprotect(code, PAGE, PROT_READ | PROT_EXEC));
		CHECK(invoke(code) == 42);
		_exit(0);
	}
	close(proceed[0]);
	CHECK(!munmap(code, PAGE));
	CHECK(write(proceed[1], "g", 1) == 1 && !close(proceed[1]));
	reap(child);
	puts("IMAGE_TEST closed-source passed: no_fd=1 parent_unmapped=1 child_fault=1 private_version=1");
}

static void unsafe_code(void)
{
	static const unsigned char bad[] = {0x31, 0xc0, 0x31, 0xc9, 0x31, 0xd2, 0x0f, 0x01, 0xef, 0xc3};
	unsigned char bytes[PAGE];
	int fd = syscall(SYS_memfd_create, "gflux-image-unsafe", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	memset(bytes, 0x90, sizeof(bytes));
	memcpy(bytes, bad, sizeof(bad));
	CHECK(fd >= 0 && write(fd, bytes, PAGE) == PAGE);
	CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
	unsigned char *code = mmap(NULL, PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
	if (code == MAP_FAILED) CHECK(errno == ENOEXEC);
	else {
		pid_t child = fork();
		int result;
		CHECK(child >= 0);
		if (!child) { CHECK(!prctl(PR_SET_DUMPABLE, 0)); invoke(code); _exit(3); }
		CHECK(waitpid(child, &result, 0) == child && WIFSIGNALED(result) && WTERMSIG(result) == SIGILL);
		CHECK(!munmap(code, PAGE));
	}
	CHECK(!close(fd));
	puts("IMAGE_TEST unsafe passed: sealed_source_not_trusted_without_validation=1");
}

struct uffd_case { int fd; unsigned char *code; atomic_int done; };
static void *minor_reader(void *argument)
{
	struct uffd_case *test = argument;
	struct pollfd pollfd = { .fd = test->fd, .events = POLLIN };
	struct uffd_msg message;
	struct uffdio_continue next = { .range = { .start = (unsigned long)test->code, .len = PAGE } };

	CHECK(poll(&pollfd, 1, 5000) == 1 && pollfd.revents == POLLIN);
	CHECK(read(test->fd, &message, sizeof(message)) == sizeof(message));
	CHECK(message.event == UFFD_EVENT_PAGEFAULT && (message.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_MINOR));
	CHECK(!ioctl(test->fd, UFFDIO_CONTINUE, &next) && next.mapped == PAGE);
	atomic_store(&test->done, 1);
	return NULL;
}

static void uffd_minor(void)
{
	int file = source_file(1, 1);
	struct uffd_case test = { .code = map_code(file, 1) };
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_MINOR_SHMEM };
	struct uffdio_register reg = { .range = { .start = (unsigned long)test.code, .len = PAGE }, .mode = UFFDIO_REGISTER_MODE_MINOR };
	pthread_t reader;

	CHECK(image_mapping(test.code) == expected_image);
	int pagemap = open("/proc/self/pagemap", O_RDONLY);
	uint64_t entry;
	CHECK(pagemap >= 0 && pread(pagemap, &entry, 8, ((uintptr_t)test.code / PAGE) * 8) == 8);
	CHECK(!(entry & (1ULL << 63)));
	/* The image-enabled initial mmap has not faulted its new PTE yet. */
	CHECK(expected_image);
	test.fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
	CHECK(test.fd >= 0 && !ioctl(test.fd, UFFDIO_API, &api));
	CHECK(api.features & UFFD_FEATURE_MINOR_SHMEM);
	CHECK(!ioctl(test.fd, UFFDIO_REGISTER, &reg));
	CHECK(!pthread_create(&reader, NULL, minor_reader, &test));
	CHECK(pread(pagemap, &entry, 8, ((uintptr_t)test.code / PAGE) * 8) == 8);
	CHECK(!(entry & (1ULL << 63)));
	CHECK(invoke(test.code) == getpid());
	CHECK(!pthread_join(reader, NULL) && atomic_load(&test.done));
	CHECK(!close(pagemap));
	CHECK(!close(test.fd) && !munmap(test.code, PAGE) && !close(file));
	puts("IMAGE_TEST uffd-minor passed: event=1 continue=1 admitted_backing=1");
}

static int compare(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return (x > y) - (x < y);
}

static void bench(unsigned int pages, unsigned int child_pages)
{
	struct shared { uint64_t entry, work; } *shared;
	uint64_t parent[ROUNDS], first[ROUNDS], work[ROUNDS], total[ROUNDS];
	int fd = source_file(pages, 1);
	uint64_t map_begin = ticks();
	unsigned char *code = map_code(fd, pages);
	uint64_t map_ticks = ticks() - map_begin, warm_begin, warm_ticks;

	CHECK(image_mapping(code) == expected_image);
	shared = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(shared != MAP_FAILED);
	warm_begin = ticks();
	for (unsigned int i = 0; i < pages; i++) CHECK(invoke(code + i * PAGE) == getpid());
	warm_ticks = ticks() - warm_begin;
	for (unsigned int i = 0; i < ROUNDS; i++) {
		uint64_t begin = ticks();
		pid_t child = fork();
		uint64_t returned = ticks();

		CHECK(child >= 0);
		if (!child) {
			shared->entry = returned - begin;
			uint64_t start = ticks();
			for (unsigned int page = 0; page < child_pages; page++)
				CHECK(invoke(code + page * PAGE) == getpid());
			shared->work = ticks() - start;
			_exit(0);
		}
		parent[i] = returned - begin;
		reap(child);
		total[i] = ticks() - begin;
		first[i] = shared->entry;
		work[i] = shared->work;
	}
	qsort(parent, ROUNDS, sizeof(*parent), compare);
	qsort(first, ROUNDS, sizeof(*first), compare);
	qsort(work, ROUNDS, sizeof(*work), compare);
	qsort(total, ROUNDS, sizeof(*total), compare);
	printf("IMAGE_BENCH image=%d pages=%u child_pages=%u samples=%u parent=%"PRIu64" child_entry=%"PRIu64" child_work=%"PRIu64" fork_work_wait=%"PRIu64" parent_p95=%"PRIu64" map=%"PRIu64" parent_warm=%"PRIu64" unit=tsc_ticks\n",
		expected_image, pages, child_pages, ROUNDS, parent[ROUNDS/2], first[ROUNDS/2],
		work[ROUNDS/2], total[ROUNDS/2], parent[(ROUNDS-1)*95/100], map_ticks, warm_ticks);
	CHECK(!munmap(code, pages * PAGE) && !munmap(shared, PAGE) && !close(fd));
}

static void write_setting(const char *name, const char *value)
{
	int fd = open(name, O_WRONLY | O_CLOEXEC);
	CHECK(fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value));
	CHECK(!close(fd));
}

static void fail_nth(void)
{
	struct gflux_path_snapshot snapshot = { };
	int stats = open("/proc/gflux_path_stats", O_RDONLY | O_CLOEXEC);
	unsigned int failures = 0, fallback = 0, converted = 0;

	/* Only an explicitly configured guest validation image may inject. */
	CHECK(expected_image && stats >= 0 && !ioctl(stats, GFLUX_PATH_STATS_SNAPSHOT, &snapshot));
	CHECK(snapshot.version == GFLUX_PATH_STATS_VERSION && !close(stats));
	CHECK(!mkdir("/dev/image-fault", 0700));
	CHECK(!mount("debugfs", "/dev/image-fault", "debugfs", 0, NULL));
	write_setting("/dev/image-fault/failslab/probability", "0");
	write_setting("/dev/image-fault/failslab/interval", "1");
	write_setting("/dev/image-fault/failslab/times", "-1");
	write_setting("/dev/image-fault/failslab/space", "0");
	write_setting("/dev/image-fault/failslab/ignore-gfp-wait", "N");
	int fd = source_file(4, 1), inject = open("/proc/self/fail-nth", O_WRONLY | O_CLOEXEC);
	CHECK(inject >= 0);
	for (unsigned int nth = 1; nth <= 128; nth++) {
		char number[16];
		int length = snprintf(number, sizeof(number), "%u", nth);
		CHECK(write(inject, number, length) == length);
		unsigned char *code = mmap(NULL, 4 * PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, PAGE);
		int error = errno;
		CHECK(write(inject, "0", 1) == 1);
		if (code == MAP_FAILED) { CHECK(error == ENOMEM); failures++; }
		else {
			CHECK(invoke(code) == getpid());
			if (image_mapping(code)) converted++; else fallback++;
			CHECK(!munmap(code, 4 * PAGE));
		}
		code = map_code(fd, 4);
		CHECK(image_mapping(code) && invoke(code) == getpid());
		CHECK(!munmap(code, 4 * PAGE));
	}
	CHECK(failures && converted && fallback);
	CHECK(!close(inject) && !close(fd) && !umount("/dev/image-fault"));
	printf("IMAGE_TEST fail-nth passed: failures=%u fallback=%u converted=%u recovery=128\n",
		failures, fallback, converted);
}

int main(int argc, char **argv)
{
	cpu_set_t allowed, pinned;
	int cpu;

	CHECK(argc >= 3);
	expected_image = atoi(argv[2]);
	CHECK(expected_image == 0 || expected_image == 1);
	CHECK(signal(SIGALRM, timeout_handler) != SIG_ERR);
	alarm(60);
	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed));
	for (cpu = 0; cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &allowed); cpu++);
	CHECK(cpu < CPU_SETSIZE);
	CPU_ZERO(&pinned); CPU_SET(cpu, &pinned);
	CHECK(!sched_setaffinity(0, sizeof(pinned), &pinned));
	if (!strcmp(argv[1], "basic")) basic();
	else if (!strcmp(argv[1], "mutable")) mutable_file();
	else if (!strcmp(argv[1], "closed-source")) closed_source();
	else if (!strcmp(argv[1], "unsafe")) unsafe_code();
	else if (!strcmp(argv[1], "uffd-minor")) uffd_minor();
	else if (!strcmp(argv[1], "fail-nth")) fail_nth();
	else if (!strcmp(argv[1], "bench")) {
		CHECK(argc == 5);
		unsigned int pages = strtoul(argv[3], NULL, 10), child_pages = strtoul(argv[4], NULL, 10);
		CHECK(pages && pages <= 1024 && child_pages <= pages);
		bench(pages, child_pages);
	} else CHECK(0);
	return 0;
}
