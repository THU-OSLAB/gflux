/* SPDX-License-Identifier: GPL-2.0 */
/* Preserve SIMD across COW, with/without TF's single post-store #DB. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d errno=%d: %s\n", __LINE__, errno, #c); exit(2); } } while (0)
static volatile sig_atomic_t *traps;
static const uint64_t xmm_pattern[2] = { 0x1357246802461357ULL, 0x8877665544332211ULL };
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
	for (unsigned int i = 0; i < 32; i++) {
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
		uint64_t observed[2] = {0};
		unsigned int debug = i < 16;
		asm volatile("movdqu (%[input]), %%xmm15; test %[debug], %[debug]; jz 1f; "
			"pushfq; orq $0x100, (%%rsp); popfq; "
			"1: movq $2, (%[page]); movdqu %%xmm15, (%[output])"
			: : [page] "r"(page), [input] "r"(xmm_pattern), [output] "r"(observed),
			    [debug] "r"(debug) : "xmm15", "cc", "memory");
		CHECK(!memcmp(observed, xmm_pattern, sizeof(observed)));
		CHECK(*page == 2 && *traps == (sig_atomic_t)(debug ? i + 1 : 16));
		CHECK(write(release[1], "G", 1) == 1);
		CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
	}
	puts("COW_DEBUG passed: copy=8 reuse=8 traps=16 tf_preserved=1");
	puts("COW_XSTATE passed: copy=16 reuse=16 xmm_preserved=1 plain_and_tf=1");
	return 0;
}
