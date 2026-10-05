/* SPDX-License-Identifier: GPL-2.0 */
/* Tracing permits application data, while runtime reservations stay private. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t traced_child;

#define CHECK(c) do { if (!(c)) { \
	fprintf(stderr, "PTRACE_RUNTIME line=%d errno=%d: %s\n", __LINE__, errno, #c); \
	if (traced_child > 0) { kill(traced_child, SIGKILL); waitpid(traced_child, NULL, 0); } \
	exit(2); } } while (0)

static volatile unsigned long word = 0x12345678;

int main(void)
{
	int status;
	pid_t child = fork();
	const uintptr_t reserved[] = { 0, 1, 2, 3, 0x100000 };

	CHECK(child >= 0);
	traced_child = child;
	if (!child) {
		CHECK(!ptrace(PTRACE_TRACEME, 0, NULL, NULL));
		CHECK(!raise(SIGSTOP));
		_exit(word == 0xabcdef ? 0 : 3);
	}
	CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status));
	errno = 0;
	CHECK(ptrace(PTRACE_PEEKDATA, child, (void *)&word, NULL) == 0x12345678 && !errno);
	for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++) {
		errno = 0;
		CHECK(ptrace(PTRACE_PEEKDATA, child, (void *)reserved[i], NULL) == -1 && errno == EIO);
		errno = 0;
		CHECK(ptrace(PTRACE_POKEDATA, child, (void *)reserved[i], (void *)0xabcdef) == -1 && errno == EIO);
	}
	CHECK(!ptrace(PTRACE_POKEDATA, child, (void *)&word, (void *)0xabcdef));
	CHECK(!ptrace(PTRACE_CONT, child, NULL, NULL));
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
	traced_child = 0;
	puts("PTRACE_RUNTIME passed: app_read=1 app_write=1 reserved_read=1 reserved_write=1 child_resumed=1");
	return 0;
}
