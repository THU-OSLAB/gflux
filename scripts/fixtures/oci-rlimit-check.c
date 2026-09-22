/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t size_signal;

static void failure(const char *what)
{
	fprintf(stderr, "[gflux-rlimit] FAILED: %s errno=%d\n", what, errno);
	exit(2);
}
#define CHECK(value, what) do { if (!(value)) failure(what); } while (0)

static void check_limit(int resource, rlim_t soft, rlim_t hard)
{
	struct rlimit value;
	CHECK(!getrlimit(resource, &value), "getrlimit");
	CHECK(value.rlim_cur == soft && value.rlim_max == hard, "configured limit value");
}

static void on_size(int signal)
{
	if (signal == SIGXFSZ)
		size_signal++;
}

int main(int argc, char **argv)
{
	struct rlimit raised = { .rlim_cur = 24, .rlim_max = 41 };
	struct sigaction action = { .sa_handler = on_size };
	struct stat st;
	int fds[64], count = 0, fd, i, status;
	char data[2048];
	pid_t child;

	if (argc == 2 && !strcmp(argv[1], "--nproc")) {
		CHECK(getuid() == 1002, "nproc unprivileged identity");
		check_limit(RLIMIT_NPROC, 0, 0);
		CHECK(fork() == -1 && errno == EAGAIN, "nproc prevents new process");
		puts("[gflux-rlimit] nproc passed: initial_exec=1 fork_denied=1");
		return 0;
	}
	CHECK(getuid() == 1000, "unprivileged identity");
	check_limit(RLIMIT_NOFILE, 24, 40);
	check_limit(RLIMIT_FSIZE, 1024, 1024);
	check_limit(RLIMIT_CORE, 0, 0);
	check_limit(RLIMIT_STACK, 8 * 1024 * 1024, 16 * 1024 * 1024);
	check_limit(RLIMIT_AS, RLIM_INFINITY, RLIM_INFINITY);
	if (argc == 2 && !strcmp(argv[1], "--child")) {
		puts("[gflux-rlimit] exec inheritance passed");
		return 0;
	}
	CHECK(setrlimit(RLIMIT_NOFILE, &raised) == -1 && errno == EPERM, "cannot raise hard ceiling");
	for (;;) {
		fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
		if (fd < 0) break;
		CHECK(count < (int)(sizeof(fds) / sizeof(fds[0])), "fd limit enforced");
		fds[count++] = fd;
	}
	CHECK(errno == EMFILE && count == 21, "nofile soft ceiling");
	for (i = 0; i < count; i++) CHECK(!close(fds[i]), "close test descriptors");
	CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGXFSZ, &action, NULL), "SIGXFSZ handler");
	fd = open("/work/gflux-rlimit-data", O_CREAT | O_EXCL | O_RDWR, 0600);
	CHECK(fd >= 0, "create bounded file");
	memset(data, 0x5a, sizeof(data));
	CHECK(write(fd, data, sizeof(data)) == 1024, "partial write at fsize ceiling");
	CHECK(write(fd, data, 1) == -1 && errno == EFBIG && size_signal == 1, "fsize EFBIG and signal");
	CHECK(!fstat(fd, &st) && st.st_size == 1024 && !fsync(fd), "bounded file persistence");
	CHECK(!close(fd) && !unlink("/work/gflux-rlimit-data"), "remove own test file");
	child = fork();
	CHECK(child >= 0, "fork");
	if (!child) {
		char *child_args[] = { "/bin/rlimit-check", "--child", NULL };
		execv(child_args[0], child_args);
		failure("child exec");
	}
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "child limit inheritance");
	puts("[gflux-rlimit] passed: values=1 nofile=1 hard_ceiling=1 fsize=1 signal=1 fork_exec=1 infinity=1");
	return 0;
}
