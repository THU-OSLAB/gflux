/* SPDX-License-Identifier: GPL-2.0 */
/* TF must survive a faulting store and produce exactly one post-store #DB. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d errno=%d: %s\n", __LINE__, errno, #c); exit(2); } } while (0)
static volatile sig_atomic_t *traps;
static void debug_trap(int sig, siginfo_t *info, void *opaque)
{
	ucontext_t *context = opaque;
	(void)info;
	if (sig != SIGTRAP || !(context->uc_mcontext.gregs[REG_EFL] & 0x100))
		_exit(3);
	context->uc_mcontext.gregs[REG_EFL] &= ~0x100UL;
	(*traps)++;
}
int main(void)
{
	struct sigaction action = { .sa_sigaction = debug_trap, .sa_flags = SA_SIGINFO };
	int ready[2], release[2], status;
	char byte;
	unsigned long *page;

	traps = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(traps != MAP_FAILED);
	*traps = 0;
	CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGTRAP, &action, NULL));
	CHECK(!pipe(ready) && !pipe(release));
	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(page != MAP_FAILED);
	for (unsigned int i = 0; i < 16; i++) {
		*page = 1;
		pid_t child = fork();
		CHECK(child >= 0);
		if (!child) {
			if (i & 1) CHECK(!munmap(page, 4096));
			CHECK(write(ready[1], "R", 1) == 1 && read(release[0], &byte, 1) == 1);
			if (!(i & 1)) CHECK(*page == 1);
			_exit(0);
		}
		CHECK(read(ready[0], &byte, 1) == 1);
		asm volatile("pushfq; orq $0x100, (%%rsp); popfq; movq $2, (%0); nop"
			: : "r"(page) : "cc", "memory");
		CHECK(*page == 2 && *traps == (sig_atomic_t)i + 1);
		CHECK(write(release[1], "G", 1) == 1);
		CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
	}
	puts("COW_DEBUG passed: copy=8 reuse=8 traps=16 tf_preserved=1");
	return 0;
}
