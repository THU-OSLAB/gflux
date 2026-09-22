/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static _Thread_local int tls_value = 7;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
static int ready, release_worker;
static volatile sig_atomic_t signal_seen;
volatile unsigned int gflux_libc_entry_pkru;
static int mpk_enabled;
#define TEST_APP_PKRU 0xffffffe3U
#define THREAD_ROUNDS 16
#define EXEC_ROUNDS 16
#define PAGE_BYTES 4096
#define MIB (1024UL * 1024)
#define GIB (1024UL * MIB)
#define TIB (1024UL * GIB)

static void fail(const char *what)
{
	/* Keep diagnostics visible even when formatted stdio is the failing path. */
	static const char prefix[] = "[gflux-libc] FAILED: ";
	if (write(STDERR_FILENO, prefix, sizeof(prefix) - 1) < 0 ||
	    write(STDERR_FILENO, what, strlen(what)) < 0 ||
	    write(STDERR_FILENO, "\n", 1) < 0)
		_exit(2);
	fprintf(stderr, "[gflux-libc] FAILED: %s errno=%d\n", what, errno);
	_exit(1);
}
#define CHECK(condition, message) do { if (!(condition)) fail(message); } while (0)

static unsigned int current_pkru(void)
{
	unsigned int a = 7, b, c = 0, d;

	__asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
	if (!(c & (1U << 4)))
		return 0;
	__asm__ volatile("rdpkru" : "=a"(a), "=d"(d) : "c"(0));
	return a;
}

static void check_mpk_domain(void)
{
	CHECK(!mpk_enabled || current_pkru() == TEST_APP_PKRU, "application MPK domain");
}

static void handler(int signal)
{
	check_mpk_domain();
	if (signal == SIGUSR1)
		signal_seen++;
}

static void test_reserved_mappings(void)
{
	static const uintptr_t reserved[] = {
		196 * MIB, 200 * MIB - PAGE_BYTES, 3 * GIB, 4 * GIB - PAGE_BYTES,
		96 * TIB, 104 * TIB, 112 * TIB + 64 * MIB };
	static const uintptr_t reclaimed[] = { 64 * MIB, 128 * MIB, 16 * TIB };
	size_t i;
	void *mapping;

	for (i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++) {
		mapping = mmap((void *)reserved[i], PAGE_BYTES, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		/* Never touch a wrongly accepted infrastructure mapping. */
		CHECK(mapping == MAP_FAILED, "reserved MAP_FIXED admission");
		mapping = mmap((void *)reserved[i], PAGE_BYTES, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		CHECK(mapping != MAP_FAILED && mapping != (void *)reserved[i], "reserved hint fallback");
		*(volatile unsigned char *)mapping = 0x5a;
		CHECK(!munmap(mapping, PAGE_BYTES), "hint mapping unmap");
	}
	mapping = mmap((void *)(196 * MIB - PAGE_BYTES), PAGE_BYTES, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	CHECK(mapping == (void *)(196 * MIB - PAGE_BYTES), "reserved boundary adjacent mapping");
	CHECK(mremap(mapping, PAGE_BYTES, 2 * PAGE_BYTES, 0) == MAP_FAILED,
	      "mremap growth into reserved range");
	CHECK(!munmap(mapping, PAGE_BYTES), "boundary mapping unmap");
	/* These VAs used to be kernel identity/vmalloc mappings. Application
	 * writes here must now use private frames, never the kernel's backing.
	 */
	for (i = 0; i < sizeof(reclaimed) / sizeof(reclaimed[0]); i++) {
		mapping = mmap((void *)reclaimed[i], PAGE_BYTES, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		CHECK(mapping == (void *)reclaimed[i], "reclaimed low kernel VA");
		memset(mapping, 0xa5, PAGE_BYTES);
		CHECK(((volatile unsigned char *)mapping)[PAGE_BYTES - 1] == 0xa5,
		      "reclaimed low VA private backing");
		CHECK(!munmap(mapping, PAGE_BYTES), "reclaimed low VA unmap");
	}
	puts("[gflux-libc] reserved mapping admission passed");
}

static void *worker(void *argument)
{
	unsigned char *buffer;

	check_mpk_domain();
	CHECK(tls_value == 7, "new thread TLS initializer");
	tls_value = 42;
	buffer = malloc(8192);
	CHECK(buffer != NULL, "thread malloc");
	memset(buffer, 0xa5, 8192);
	CHECK(buffer[4096] == 0xa5, "thread memory fault");
	free(buffer);
	CHECK(!pthread_mutex_lock(&mutex), "worker mutex lock");
	ready = 1;
	CHECK(!pthread_cond_signal(&condition), "worker signal");
	while (!release_worker)
		CHECK(!pthread_cond_wait(&condition, &mutex), "worker cond wait");
	CHECK(tls_value == 42, "thread TLS across futex wait");
	CHECK(!pthread_mutex_unlock(&mutex), "worker mutex unlock");
	check_mpk_domain();
	return argument;
}

int main(int argc, char **argv)
{
	struct utsname uts;
	struct sigaction action = { .sa_handler = handler };
	struct timespec before, after, delay = { .tv_nsec = 20000000 };
	struct stat st;
	static const char contents[] = "guest-owned file data";
	char buffer[sizeof(contents)];
	pthread_t thread;
	void *result;
	pid_t child;
	int fd, status, round;

	mpk_enabled = current_pkru() == TEST_APP_PKRU;
	CHECK(!mpk_enabled || gflux_libc_entry_pkru == TEST_APP_PKRU, "initial ELF MPK domain");
	if (getenv("GFLUX_EXPECT_MPK_DOMAIN") && !strcmp(getenv("GFLUX_EXPECT_MPK_DOMAIN"), "1"))
		CHECK(mpk_enabled, "exec lost MPK domain");
	setbuf(stdout, NULL);
	setbuf(stderr, NULL);
	CHECK(argc >= 1 && argv[0] != NULL && tls_value == 7, "libc startup stack/TLS");
	if (argc == 2 && !strcmp(argv[1], "--exec-child")) {
		CHECK(getpid() > 1 && getppid() == 1, "exec child identity");
		CHECK(getenv("GFLUX_LIBC_TEST") && !strcmp(getenv("GFLUX_LIBC_TEST"), "1"),
		      "exec environment");
		puts("[gflux-libc] exec child passed");
		return 0;
	}
	CHECK(getpid() == 1, "init pid");
	puts("[gflux-init] application entry reached");
	test_reserved_mappings();
	CHECK(!uname(&uts) && !strncmp(uts.release, "6.6", 3), "uname");
	tls_value = 99;
	for (round = 0; round < THREAD_ROUNDS; round++) {
		ready = release_worker = 0;
		CHECK(!pthread_create(&thread, NULL, worker, (void *)(uintptr_t)0x1234), "pthread_create");
		CHECK(!pthread_mutex_lock(&mutex), "parent mutex lock");
		while (!ready)
			CHECK(!pthread_cond_wait(&condition, &mutex), "parent cond wait");
		release_worker = 1;
		CHECK(!pthread_cond_signal(&condition), "parent signal");
		CHECK(!pthread_mutex_unlock(&mutex), "parent mutex unlock");
		CHECK(!pthread_join(thread, &result) && result == (void *)(uintptr_t)0x1234,
		      "pthread_join result");
		CHECK(tls_value == 99, "parent TLS isolation");
	}
	puts("[gflux-libc] pthread/TLS/futex passed");
	CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGUSR1, &action, NULL), "sigaction");
	for (round = 0; round < THREAD_ROUNDS; round++)
		CHECK(!raise(SIGUSR1) && signal_seen == round + 1 && tls_value == 99, "libc signal return");
	CHECK(!clock_gettime(CLOCK_MONOTONIC, &before), "clock_gettime before");
	CHECK(!nanosleep(&delay, NULL), "nanosleep");
	CHECK(!clock_gettime(CLOCK_MONOTONIC, &after), "clock_gettime after");
	CHECK(after.tv_sec > before.tv_sec ||
	      (after.tv_sec == before.tv_sec && after.tv_nsec > before.tv_nsec), "monotonic clock");
	fd = open("/gflux-libc-test", O_CREAT | O_TRUNC | O_RDWR, 0600);
	CHECK(fd >= 0, "ramfs open");
	CHECK(write(fd, contents, sizeof(contents)) == sizeof(contents), "ramfs write");
	CHECK(lseek(fd, 0, SEEK_SET) == 0, "ramfs seek");
	CHECK(read(fd, buffer, sizeof(buffer)) == sizeof(buffer) &&
	      !memcmp(buffer, contents, sizeof(buffer)), "ramfs read");
	CHECK(!fstat(fd, &st) && st.st_size == sizeof(contents), "ramfs stat");
	CHECK(!close(fd) && !unlink("/gflux-libc-test"), "ramfs close/unlink");
	for (round = 0; round < EXEC_ROUNDS; round++) {
		child = fork();
		CHECK(child >= 0, "libc fork");
		if (!child) {
			char *args[] = { "/init", "--exec-child", NULL };
			char *environment[] = { "GFLUX_LIBC_TEST=1", mpk_enabled ?
				"GFLUX_EXPECT_MPK_DOMAIN=1" : "GFLUX_EXPECT_MPK_DOMAIN=0", NULL };

			check_mpk_domain();
			execve(args[0], args, environment);
			fail("libc execve");
		}
		CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
		      "exec child wait");
	}
	CHECK(printf("[gflux-libc] formatted %s=%d\n", "stdio", 7) > 0, "formatted stdio");
	check_mpk_domain();
	if (mpk_enabled)
		puts("[gflux-libc] MPK domain passed: startup=1 threads=1 signal=1 fork_exec=1");
	puts("[gflux-libc] regressions passed: startup_tls=1 pthread_futex=1 signal=1 clock=1 ramfs=1 fork_exec=1 thread_rounds=16 exec_rounds=16");
	for (;;)
		pause();
}
