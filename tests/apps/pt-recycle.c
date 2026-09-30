/* SPDX-License-Identifier: GPL-2.0 */
/* Empty-table recycling across THP collapse, fork/COW, split and unmap. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
#define HUGE (2UL * 1024 * 1024)
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d errno=%d: %s\n", __LINE__, errno, #c); exit(2); } } while (0)

int main(void)
{
	for (unsigned int round = 0; round < 16; round++) {
		unsigned char *mapping = mmap(NULL, 2 * HUGE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		CHECK(mapping != MAP_FAILED);
		volatile unsigned char *page = (void *)(((uintptr_t)mapping + HUGE - 1) & ~(HUGE - 1));
		for (unsigned long offset = 0; offset < HUGE; offset += 4096)
			page[offset] = 42;
		CHECK(!madvise((void *)page, HUGE, MADV_COLLAPSE));
		pid_t child = fork();
		CHECK(child >= 0);
		if (!child) {
			page[4096] = 19;
			CHECK(page[4096] == 19 && page[HUGE - 4096] == 42);
			_exit(0);
		}
		int status;
		CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
		CHECK(page[4096] == 42);
		CHECK(!mprotect((void *)(page + 4096), 4096, PROT_READ));
		CHECK(!mprotect((void *)(page + 4096), 4096, PROT_READ | PROT_WRITE));
		page[4096] = 51;
		CHECK(page[4096] == 51 && page[HUGE - 4096] == 42);
		CHECK(!munmap(mapping, 2 * HUGE));
	}
	puts("PT_RECYCLE passed: rounds=16 collapse=1 cow=1 split=1 unmap=1");
	return 0;
}
