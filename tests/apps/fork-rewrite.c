/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/sched.h>
#include <linux/magic.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/runtime.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s errno=%d\n", __func__, __LINE__, #c, errno); _exit(2); } } while (0)
static unsigned char *code;
static atomic_int ready, stop;
static atomic_uint rewrites;
static int worker_cpu;

static void timeout_handler(int signal)
{
	(void)signal;
	_exit(124);
}

static void setup_code(void)
{
	static const unsigned char bytes[] = { 0xb8, SYS_getpid, 0, 0, 0, 0x0f, 0x05, 0xc3 };
	code = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(code != MAP_FAILED);
	memcpy(code, bytes, sizeof(bytes));
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_EXEC));
	CHECK(((long (*)(void))code)() == getpid());
}

static void check_child_code(void)
{
	CHECK(((long (*)(void))code)() == getpid());
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_WRITE));
	/* Unpublishing inherited code must restore its original syscall bytes. */
	CHECK(code[5] == 0x0f && code[6] == 0x05);
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_EXEC));
	CHECK(((long (*)(void))code)() == getpid());
}

static void wait_child(pid_t child)
{
	int status;
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void zombie_case(void)
{
	/* Exceed the 64 R0 root slots while retaining every task_struct. Exited
	 * children no longer need App return operands or an address-space lease.
	 * Waiting without reaping makes an RCU-delayed task destructor insufficient.
	 */
	pid_t children[96];

	for (unsigned int i = 0; i < 96; i++) {
		siginfo_t info = { };
		pid_t child = fork();

		if (child < 0)
			fprintf(stderr, "fork failed with %u unreaped children\n", i);
		CHECK(child >= 0);
		if (!child) {
			CHECK(((long (*)(void))code)() == getpid());
			_exit(0);
		}
		children[i] = child;
		CHECK(!waitid(P_PID, child, &info, WEXITED | WNOWAIT));
		CHECK(info.si_pid == child && info.si_code == CLD_EXITED && !info.si_status);
	}
	for (unsigned int i = 0; i < 96; i++) wait_child(children[i]);
	check_child_code();
	puts("unreaped child lifetime passed: zombies=96 parent_rewrite=1");
}

enum { RETURN_THREADS = 16 };
static atomic_int return_ready, return_release, return_seen[RETURN_THREADS];
static _Thread_local volatile sig_atomic_t return_signals;
struct return_worker_arg { int id, cpu; pid_t pid; };

static void return_signal(int signal)
{
	(void)signal;
	return_signals++;
}

static void *return_worker(void *argument)
{
	struct return_worker_arg *arg = argument;
	cpu_set_t set;

	CPU_ZERO(&set); CPU_SET(arg->cpu, &set);
	CHECK(!sched_setaffinity(0, sizeof(set), &set));
	return_signals = 0;
	atomic_fetch_add(&return_ready, 1);
	while (!atomic_load(&return_release)) {
		CHECK(getpid() == arg->pid);
		atomic_store(&return_seen[arg->id], return_signals);
		sched_yield();
	}
	CHECK(return_signals == 1);
	return NULL;
}

static void return_storage_case(void)
{
	pthread_t threads[RETURN_THREADS];
	struct return_worker_arg args[RETURN_THREADS];
	struct sigaction action = { .sa_handler = return_signal };
	struct rlimit no_core = {0, 0};
	cpu_set_t allowed;
	int cpus[CPU_SETSIZE], count = 0, status;
	pid_t parent = getpid(), child;

	CHECK(!setrlimit(RLIMIT_CORE, &no_core));
	CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGUSR1, &action, NULL));
	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed));
	for (int cpu = 0; cpu < CPU_SETSIZE; cpu++)
		if (CPU_ISSET(cpu, &allowed)) cpus[count++] = cpu;
	CHECK(count > 0);
	for (unsigned int round = 0; round < 3; round++) {
		atomic_store(&return_ready, 0);
		atomic_store(&return_release, 0);
		for (unsigned int i = 0; i < RETURN_THREADS; i++) {
			atomic_store(&return_seen[i], 0);
			args[i] = (struct return_worker_arg){i, cpus[i % count], parent};
			CHECK(!pthread_create(&threads[i], NULL, return_worker, &args[i]));
		}
		while (atomic_load(&return_ready) != RETURN_THREADS) sched_yield();
		for (unsigned int i = 0; i < RETURN_THREADS; i++)
			CHECK(!pthread_kill(threads[i], SIGUSR1));
		for (unsigned int i = 0; i < RETURN_THREADS; i++)
			while (!atomic_load(&return_seen[i])) sched_yield();
		child = fork();
		CHECK(child >= 0);
		if (!child) {
			for (unsigned int i = 0; i < 128; i++) CHECK(getpid() != parent);
			CHECK(!raise(SIGUSR1) && return_signals == 1);
			_exit(0);
		}
		wait_child(child);
		atomic_store(&return_release, 1);
		for (unsigned int i = 0; i < RETURN_THREADS; i++) CHECK(!pthread_join(threads[i], NULL));
		/* Allow deferred destruction before recreating a full set of tasks. */
		usleep(20000);
	}
	child = fork();
	CHECK(child >= 0);
	if (!child) {
		/* The last word of the runtime-header page must be App read-only. */
		*(volatile unsigned long *)(GFLUX_RUNTIME_HEADER_ADDR + GFLUX_RUNTIME_HEADER_BYTES - sizeof(unsigned long)) = 1;
		_exit(3);
	}
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
	puts("return storage passed: threads=16 rounds=3 signal_return=1 fork_private=1 readonly=1");
}

static const unsigned char answer7[] = { 0xb8, 7, 0, 0, 0, 0xc3 };
static const unsigned char answer42[] = { 0xb8, 42, 0, 0, 0, 0xc3 };

static void rwx_demand_case(void)
{
	unsigned char *fresh = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(fresh != MAP_FAILED);
	memcpy(fresh, answer42, sizeof(answer42)); /* First write must demand-fault. */
	CHECK(((long (*)(void))fresh)() == 42);
	CHECK(!madvise(fresh, 4096, MADV_DONTNEED));
	memcpy(fresh, answer7, sizeof(answer7));
	CHECK(((long (*)(void))fresh)() == 7);
	CHECK(!munmap(fresh, 4096));
}

static void rwx_cow_case(void)
{
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		memcpy(code, answer7, sizeof(answer7)); /* Private child COW. */
		CHECK(((long (*)(void))code)() == 7);
		_exit(0);
	}
	wait_child(child);
	CHECK(((long (*)(void))code)() == getpid());
	memcpy(code, answer42, sizeof(answer42)); /* Parent write-protected PTE. */
	CHECK(((long (*)(void))code)() == 42);
}

static void rwx_gup_case(void)
{
	int status, memory = open("/proc/self/mem", O_RDWR);
	CHECK(memory >= 0);
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
	CHECK(pwrite(memory, answer7, sizeof(answer7), (off_t)code) == sizeof(answer7));
	CHECK(((long (*)(void))code)() == 7);
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_EXEC));
	errno = 0;
	CHECK(pwrite(memory, answer42, sizeof(answer42), (off_t)code) == -1 && errno == EIO);
	CHECK(((long (*)(void))code)() == 7);
	CHECK(!close(memory));
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		static const unsigned char forbidden[] = {
			0x31, 0xc0, 0x31, 0xc9, 0x31, 0xd2, 0x0f, 0x01, 0xef, 0xc3 };
		memcpy(code, forbidden, sizeof(forbidden));
		((void (*)(void))code)();
		_exit(4);
	}
	CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGILL);
	CHECK(((long (*)(void))code)() == 7);
}

static void fork_case(const char *mode)
{
	for (int round = 0; round < 32; round++) {
		pid_t child;
		if (!strcmp(mode, "clone-vfork"))
			child = syscall(SYS_clone, CLONE_VFORK | SIGCHLD, NULL, NULL, NULL, 0);
		else if (!strcmp(mode, "clone"))
			child = syscall(SYS_clone, SIGCHLD, NULL, NULL, NULL, 0);
		else if (!strcmp(mode, "clone3") || !strcmp(mode, "clone3-vfork")) {
			struct clone_args args = { .exit_signal = SIGCHLD,
				.flags = !strcmp(mode, "clone3-vfork") ? CLONE_VFORK : 0 };
			child = syscall(SYS_clone3, &args, sizeof(args));
		} else if (!strcmp(mode, "vfork"))
			child = vfork();
		else
			child = fork();
		CHECK(child >= 0);
		if (!child) {
			if (!strcmp(mode, "vfork")) {
				execl("/bin/fork-rewrite", "fork-rewrite", "exec", NULL);
				_exit(3);
			}
			check_child_code();
			_exit(0);
		}
		wait_child(child);
		CHECK(((long (*)(void))code)() == getpid());
	}
}

static void *rewrite_worker(void *unused)
{
	cpu_set_t cpus;
	(void)unused;
	CPU_ZERO(&cpus); CPU_SET(worker_cpu, &cpus);
	CHECK(!sched_setaffinity(0, sizeof(cpus), &cpus));
	atomic_store(&ready, 1);
	while (!atomic_load(&stop)) {
		/* One transaction: externally the page remains RX, internally its
		 * bytes, admission and rewrite records are temporarily changing.
		 */
		CHECK(!mprotect(code, 4096, PROT_READ | PROT_EXEC));
		atomic_fetch_add(&rewrites, 1);
	}
	return NULL;
}

static void race_case(void)
{
	cpu_set_t available, cpus;
	pthread_t thread;
	int first = -1;
	worker_cpu = -1;
	CHECK(!sched_getaffinity(0, sizeof(available), &available));
	for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) if (CPU_ISSET(cpu, &available)) {
		if (first < 0) first = cpu;
		else { worker_cpu = cpu; break; }
	}
	CHECK(worker_cpu >= 0);
	CPU_ZERO(&cpus); CPU_SET(first, &cpus);
	CHECK(!sched_setaffinity(0, sizeof(cpus), &cpus));
	CHECK(!pthread_create(&thread, NULL, rewrite_worker, NULL));
	while (!atomic_load(&ready)) asm volatile("pause");
	fork_case("fork");
	atomic_store(&stop, 1);
	CHECK(!pthread_join(thread, NULL));
	CHECK(atomic_load(&rewrites) > 0);
	printf("concurrent rewrites=%u\n", atomic_load(&rewrites));
}

static void write_setting(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	CHECK(fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value));
	CHECK(!close(fd));
}

static int uffd;
static atomic_uint uffd_events;
static atomic_int uffd_stop;
static pthread_t uffd_thread;
static void *uffd_page;

static void *uffd_reader(void *unused)
{
	struct pollfd fd = { .fd = uffd, .events = POLLIN };
	(void)unused;
	while (!atomic_load(&uffd_stop)) {
		int ret = poll(&fd, 1, 10);
		CHECK(ret >= 0);
		if (!ret) continue;
		CHECK(fd.revents == POLLIN);
		/* The fork event is queued, but read() has not acknowledged it.
		 * Republishing needs the parent's rewrite lock. Holding that lock
		 * across event completion deadlocks here, on success AND failure.
		 */
		CHECK(!mprotect(code, 4096, PROT_READ | PROT_EXEC));
		atomic_fetch_add(&uffd_events, 1);
		struct uffd_msg message;
		CHECK(read(uffd, &message, sizeof(message)) == sizeof(message));
		CHECK(message.event == UFFD_EVENT_FORK);
		CHECK(!close(message.arg.fork.ufd));
	}
	return NULL;
}

static void uffd_start(void)
{
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_EVENT_FORK };
	uffd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
	CHECK(uffd >= 0 && !ioctl(uffd, UFFDIO_API, &api));
	CHECK(api.features & UFFD_FEATURE_EVENT_FORK);
	/* Low address: enqueue the fork event before copying most other VMAs. */
	uffd_page = mmap((void *)0x10000000, 4096, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	CHECK(uffd_page == (void *)0x10000000);
	*(volatile char *)uffd_page = 1;
	struct uffdio_register reg = { .range = { .start = (unsigned long)uffd_page,
		.len = 4096 }, .mode = UFFDIO_REGISTER_MODE_MISSING };
	CHECK(!ioctl(uffd, UFFDIO_REGISTER, &reg));
	CHECK(!pthread_create(&uffd_thread, NULL, uffd_reader, NULL));
}

static void uffd_finish(void)
{
	atomic_store(&uffd_stop, 1);
	CHECK(!pthread_join(uffd_thread, NULL));
	CHECK(atomic_load(&uffd_events) > 0);
	CHECK(!close(uffd) && !munmap(uffd_page, 4096));
	printf("userfaultfd fork events=%u\n", atomic_load(&uffd_events));
}

static void expect_access_fault(volatile unsigned char *page, int write_access)
{
	int status;
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		/* Expected faults must not launch host core-reporting services. */
		CHECK(!prctl(PR_SET_DUMPABLE, 0));
		if (write_access) *page = 0x77;
		else { unsigned char value = *page; (void)value; }
		_exit(3);
	}
	CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
	      WTERMSIG(status) == SIGSEGV);
}

static void protection_case(void)
{
	unsigned char *pages = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(pages != MAP_FAILED);
	memset(pages, 0x11, 3 * 4096);
	for (int round = 0; round < 16; round++) {
		CHECK(!mprotect(pages, 3 * 4096, PROT_READ));
		expect_access_fault(pages, 1);
		CHECK(!mprotect(pages, 3 * 4096, PROT_READ | PROT_WRITE));
		CHECK(pages[4096] == 0x11);
		CHECK(!mprotect(pages + 4096, 4096, PROT_NONE));
		expect_access_fault(pages + 4096, 0);
		CHECK(!mprotect(pages + 4096, 4096, PROT_READ | PROT_WRITE));
		pid_t child = fork();
		CHECK(child >= 0);
		if (!child) {
			CHECK(!mprotect(pages, 3 * 4096, PROT_READ));
			CHECK(!mprotect(pages, 3 * 4096, PROT_READ | PROT_WRITE));
			pages[4096] = 0x33;
			CHECK(pages[4096] == 0x33);
			_exit(0);
		}
		wait_child(child);
		CHECK(pages[4096] == 0x11); /* mprotect must not bypass private COW. */
		pages[0] = (unsigned char)round;
	}
	CHECK(!munmap(pages, 3 * 4096));
}

static atomic_int wp_done;

static void *wp_writer(void *page)
{
	*(volatile unsigned char *)page = 0x77;
	atomic_store(&wp_done, 1);
	return NULL;
}

static void protection_uffd_case(void)
{
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_PAGEFAULT_FLAG_WP };
	int fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
	CHECK(fd >= 0 && !ioctl(fd, UFFDIO_API, &api));
	unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(page != MAP_FAILED);
	*page = 0x42;
	struct uffdio_register reg = { .range = { .start = (unsigned long)page,
		.len = 4096 }, .mode = UFFDIO_REGISTER_MODE_WP };
	CHECK(!ioctl(fd, UFFDIO_REGISTER, &reg));
	struct uffdio_writeprotect wp = { .range = reg.range, .mode = UFFDIO_WRITEPROTECT_MODE_WP };
	CHECK(!ioctl(fd, UFFDIO_WRITEPROTECT, &wp));
	CHECK(!mprotect(page, 4096, PROT_READ));
	CHECK(!mprotect(page, 4096, PROT_READ | PROT_WRITE));
	pthread_t writer;
	CHECK(!pthread_create(&writer, NULL, wp_writer, page));
	struct pollfd pollfd = { .fd = fd, .events = POLLIN };
	CHECK(poll(&pollfd, 1, 5000) == 1 && pollfd.revents == POLLIN);
	struct uffd_msg message;
	CHECK(read(fd, &message, sizeof(message)) == sizeof(message));
	CHECK(message.event == UFFD_EVENT_PAGEFAULT &&
	      (message.arg.pagefault.flags & (UFFD_PAGEFAULT_FLAG_WP | UFFD_PAGEFAULT_FLAG_WRITE)) ==
	      (UFFD_PAGEFAULT_FLAG_WP | UFFD_PAGEFAULT_FLAG_WRITE));
	CHECK(!atomic_load(&wp_done) && *page == 0x42);
	wp.mode = 0;
	CHECK(!ioctl(fd, UFFDIO_WRITEPROTECT, &wp));
	CHECK(!pthread_join(writer, NULL) && atomic_load(&wp_done) && *page == 0x77);
	CHECK(!close(fd) && !munmap(page, 4096));
}

static void fail_nth_case(int with_uffd)
{
	unsigned int failures = 0, successes = 0;
	unsigned int failed_events = 0;
	struct gflux_path_snapshot snapshot = { };
	struct statfs filesystem;
	/* Prove this is the native test VM before configuring fault injection.
	 * Never arm the host kernel if this fixture is invoked accidentally.
	 */
	int stats = open("/proc/gflux_path_stats", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	CHECK(stats >= 0 && !ioctl(stats, GFLUX_PATH_STATS_SNAPSHOT, &snapshot));
	CHECK(snapshot.version == GFLUX_PATH_STATS_VERSION && snapshot.tsc_hz);
	CHECK(!close(stats) && !statfs("/dev", &filesystem) && filesystem.f_type == TMPFS_MAGIC);
	CHECK(!mkdir("/dev/fault", 0700));
	CHECK(!mount("none", "/dev/fault", "debugfs", 0, NULL));
	/* Global probability stays zero: only this task's fail-nth is armed. */
	write_setting("/dev/fault/failslab/probability", "0");
	write_setting("/dev/fault/failslab/ignore-gfp-wait", "0");
	write_setting("/dev/fault/failslab/verbose", "2");
	unsigned char *pages = mmap(NULL, 32 * 4096, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(pages != MAP_FAILED);
	memset(pages, 0x5a, 32 * 4096);
	for (int i = 0; i < 32; i += 2)
		CHECK(!mprotect(pages + i * 4096, 4096, PROT_READ));
	int fd = open("/proc/self/fail-nth", O_WRONLY);
	CHECK(fd >= 0);
	if (with_uffd) uffd_start();
	for (unsigned int nth = 1; nth <= 192; nth++) {
		char number[16];
		int length = snprintf(number, sizeof(number), "%u", nth);
		printf("fail-nth attempt=%u\n", nth);
		unsigned int before = atomic_load(&uffd_events);
		CHECK(write(fd, number, length) == length);
		pid_t child = syscall(SYS_fork);
		int error = errno;
		if (!child) _exit(0); /* Linux clears fail-nth in the new task. */
		CHECK(write(fd, "0", 1) == 1);
		if (child < 0) { CHECK(error == ENOMEM); failures++; }
		else { wait_child(child); successes++; }
		if (child < 0 && atomic_load(&uffd_events) != before) failed_events++;
		/* A leaked parent transaction lock hangs here, even after an
		 * allocation failure before the final arch_dup_mmap hook.
		 */
		check_child_code();
	}
	CHECK(failures >= 8 && successes > 0);
	if (with_uffd) {
		uffd_finish();
		CHECK(failed_events > 0);
		printf("userfaultfd failed forks with completed events=%u\n", failed_events);
	}
	printf("fail-nth failures=%u successes=%u recovery=192\n", failures, successes);
	CHECK(!close(fd) && !munmap(pages, 32 * 4096));
	CHECK(!umount("/dev/fault"));
}

int main(int argc, char **argv)
{
	CHECK(argc == 2);
	setvbuf(stdout, NULL, _IONBF, 0);
	CHECK(signal(SIGALRM, timeout_handler) != SIG_ERR);
	alarm(90);
	setup_code();
	if (!strcmp(argv[1], "exec")) _exit(0);
	if (!strcmp(argv[1], "race")) race_case();
	else if (!strcmp(argv[1], "return-storage")) return_storage_case();
	else if (!strcmp(argv[1], "zombies")) zombie_case();
	else if (!strcmp(argv[1], "rwx-demand")) rwx_demand_case();
	else if (!strcmp(argv[1], "rwx-cow")) rwx_cow_case();
	else if (!strcmp(argv[1], "rwx-gup")) rwx_gup_case();
	else if (!strcmp(argv[1], "fail-nth")) fail_nth_case(0);
	else if (!strcmp(argv[1], "uffd-fail-nth")) fail_nth_case(1);
	else if (!strcmp(argv[1], "protect-data")) protection_case();
	else if (!strcmp(argv[1], "protect-uffd")) protection_uffd_case();
	else if (!strcmp(argv[1], "uffd")) {
		uffd_start();
		fork_case("fork");
		uffd_finish();
	}
	else if (!strcmp(argv[1], "fork") || !strcmp(argv[1], "clone") ||
		 !strcmp(argv[1], "clone3") || !strcmp(argv[1], "vfork") ||
		 !strcmp(argv[1], "clone-vfork") || !strcmp(argv[1], "clone3-vfork"))
		fork_case(argv[1]);
	else CHECK(0);
	CHECK(!munmap(code, 4096));
	printf("fork-rewrite %s passed\n", argv[1]);
	return 0;
}
