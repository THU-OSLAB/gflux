// SPDX-License-Identifier: GPL-2.0
/* Saturate live native root capabilities, then exercise deferred reuse. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHILD_BOUND 128

static void timeout_handler(int signal)
{
	(void)signal;
	_exit(124);
}

static int wait_child(pid_t child)
{
	int status;
	pid_t result;

	do {
		result = waitpid(child, &status, 0);
	} while (result < 0 && errno == EINTR);
	return result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int main(void)
{
	pid_t children[CHILD_BOUND], child;
	volatile uint64_t *page;
	int pipefd[2], count = 0, error = 0, failed = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (signal(SIGALRM, timeout_handler) == SIG_ERR || pipe(pipefd))
		return 1;
	alarm(30);
	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED)
		return 2;
	*page = UINT64_C(0x123456789abcdef0);
	for (; count < CHILD_BOUND; count++) {
		child = fork();
		if (child < 0) {
			error = errno;
			break;
		}
		if (!child) {
			char byte;
			ssize_t result;

			close(pipefd[1]);
			*page = (uint64_t)getpid();
			do {
				result = read(pipefd[0], &byte, 1);
			} while (result < 0 && errno == EINTR);
			_exit(result == 0 && *page == (uint64_t)getpid() ? 0 : 3);
		}
		children[count] = child;
	}
	printf("[native-mm-capacity] live_children=%d admission_errno=%d\n", count, error);
	/* A full table must remain full while these children are genuinely live. */
	failed = count < 8 || count == CHILD_BOUND || error != ENOMEM;
	if (!failed) {
		child = fork();
		if (!child)
			_exit(4);
		if (child >= 0) {
			(void)wait_child(child);
			failed = 1;
		} else if (errno != ENOMEM) {
			failed = 1;
		}
	}
	close(pipefd[1]);
	close(pipefd[0]);
	for (int i = 0; i < count; i++)
		if (!wait_child(children[i]))
			failed = 1;
	if (failed || *page != UINT64_C(0x123456789abcdef0))
		return 5;
	/* waitpid does not itself complete RCU task-tail destruction. */
	for (int i = 0; i < 4 * count; i++) {
		child = fork();
		if (child < 0) {
			perror("fork after reaping");
			return 6;
		}
		if (!child)
			_exit(0);
		if (!wait_child(child))
			return 7;
	}
	if (munmap((void *)page, 4096))
		return 8;
	alarm(0);
	printf("[native-mm-capacity] passed: live_limit_preserved=1 cow_preserved=1 reuse_forks=%d\n",
	       4 * count);
	return 0;
}
