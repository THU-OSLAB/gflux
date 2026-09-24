/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/mpk.h"

static void failure(const char *what)
{
	fprintf(stderr, "[gflux-cap] FAILED: %s errno=%d\n", what, errno);
	exit(2);
}
#define CHECK(value, what) do { if (!(value)) failure(what); } while (0)

int main(int argc, char **argv)
{
	struct __user_cap_header_struct header = { .version = _LINUX_CAPABILITY_VERSION_3, .pid = 0 };
	struct __user_cap_data_struct data[2];
	uint64_t permitted, effective, inheritable, bounding = 0, ambient = 0, authority, expected_inh;
	int root, empty, active, high_cap, outside, fd, status;
	unsigned int cap, value, high;
	pid_t child;

	CHECK(argc >= 2, "mode argument");
	root = !strcmp(argv[1], "root");
	empty = !strcmp(argv[1], "empty");
	high_cap = !strcmp(argv[1], "high");
	outside = !strcmp(argv[1], "outside");
	active = !strcmp(argv[1], "ambient") || outside;
	CHECK(root || empty || high_cap || active || !strcmp(argv[1], "cleared"), "known mode");
	CHECK(getuid() == (root || empty || high_cap ? 0U : 1000U), "configured user");
	CHECK(!syscall(SYS_capget, &header, data), "capget");
	permitted = data[0].permitted | (uint64_t)data[1].permitted << 32;
	effective = data[0].effective | (uint64_t)data[1].effective << 32;
	inheritable = data[0].inheritable | (uint64_t)data[1].inheritable << 32;
	for (cap = 0; cap <= CAP_LAST_CAP; cap++) {
		int b = prctl(PR_CAPBSET_READ, (unsigned long)cap, 0UL, 0UL, 0UL);
		int a = prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, (unsigned long)cap, 0UL, 0UL);
		CHECK(b >= 0 && a >= 0, "capability prctl query");
		if (b) bounding |= 1ULL << cap;
		if (a) ambient |= 1ULL << cap;
	}
	authority = root ? 1ULL << CAP_CHOWN : high_cap ? 1ULL << CAP_CHECKPOINT_RESTORE : active ? 1ULL << CAP_SYS_NICE : 0;
	expected_inh = root || empty || high_cap ? 0 : 1ULL << CAP_SYS_NICE;
	CHECK(permitted == authority && effective == authority && inheritable == expected_inh,
	      "post-exec capability sets");
	CHECK(bounding == (root ? 1ULL << CAP_CHOWN : high_cap ? 1ULL << CAP_CHECKPOINT_RESTORE : empty || outside ? 0 : 1ULL << CAP_SYS_NICE), "bounding set");
	CHECK(ambient == (active ? 1ULL << CAP_SYS_NICE : 0), "ambient set");
	CHECK(prctl(PR_GET_KEEPCAPS, 0UL, 0UL, 0UL, 0UL) == 0, "no bootstrap keepcaps leakage");
	CHECK(prctl(PR_GET_NO_NEW_PRIVS, 0UL, 0UL, 0UL, 0UL) == 1, "no new privileges");
	__asm__ volatile("rdpkru" : "=a"(value), "=d"(high) : "c"(0));
	CHECK(value == GFLUX_MPK_APP_PKRU, "unchanged MPK application domain");
	CHECK(sethostname("forbidden", 9) == -1 && errno == EPERM, "no bootstrap SYS_ADMIN leakage");
	data[0].permitted |= 1U << CAP_SYS_ADMIN;
	data[0].effective |= 1U << CAP_SYS_ADMIN;
	CHECK(syscall(SYS_capset, &header, data) == -1 && errno == EPERM, "cannot regain dropped capability");
	if (active)
		CHECK(!setpriority(PRIO_PROCESS, 0, -5), "ambient SYS_NICE authority");
	else
		CHECK(setpriority(PRIO_PROCESS, 0, -5) == -1 && (errno == EACCES || errno == EPERM), "SYS_NICE denied");
	fd = open("/work/gflux-cap-test", O_CREAT | O_EXCL | O_RDWR, 0600);
	CHECK(fd >= 0, "create own capability test file");
	if (root)
		CHECK(!fchown(fd, 1001, 1001), "CHOWN authority");
	else
		CHECK(fchown(fd, 1001, 1001) == -1 && errno == EPERM, "CHOWN denied");
	CHECK(!close(fd) && !unlink("/work/gflux-cap-test"), "remove own test file");
	if (argc == 2) {
		child = fork();
		CHECK(child >= 0, "fork");
		if (!child) {
			char *args[] = { "/bin/cap-check", argv[1], "--child", NULL };
			execv(args[0], args);
			failure("child exec");
		}
		CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "capability inheritance");
	}
	printf("[gflux-cap] passed: mode=%s sets=1 authority=1 no_regain=1 keepcaps_cleared=1 mpk=1 fork_exec=%d\n", argv[1], argc == 2);
	return 0;
}
