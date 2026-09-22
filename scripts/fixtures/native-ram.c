// SPDX-License-Identifier: GPL-2.0
/* Run in the ordinary OCI guest with at least 512 MiB QEMU RAM. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

#define MIB (1024UL * 1024)
#define BYTES (160 * MIB)
#define PAGE 4096

static void fail(const char *what)
{
	perror(what);
	exit(1);
}

int main(void)
{
	struct sysinfo info;
	volatile uint64_t *memory;
	int status;
	pid_t child;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (sysinfo(&info))
		fail("sysinfo");
	printf("[native-ram] total_bytes=%llu allocation_bytes=%lu\n",
	       (unsigned long long)info.totalram * info.mem_unit, BYTES);
	if ((uint64_t)info.totalram * info.mem_unit < 256 * MIB) {
		fputs("[native-ram] insufficient reported RAM (need 512M VM)\n", stderr);
		return 2;
	}
	memory = mmap(NULL, BYTES, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (memory == MAP_FAILED)
		fail("mmap");
	/* Every page must be backed, not merely a large lazy VMA. */
	for (size_t i = 0; i < BYTES / sizeof(*memory); i += PAGE / sizeof(*memory))
		memory[i] = i ^ UINT64_C(0x41e23c987abc0123);
	child = fork();
	if (child < 0)
		fail("fork");
	if (!child) {
		for (size_t i = 0; i < BYTES / sizeof(*memory); i += PAGE / sizeof(*memory)) {
			if (memory[i] != (i ^ UINT64_C(0x41e23c987abc0123)))
				_exit(3);
			/* Sparse COW, retaining most original pages in both mms. */
			if (!(i % (16 * PAGE / sizeof(*memory))))
				memory[i] = ~memory[i];
		}
		_exit(0);
	}
	if (waitpid(child, &status, 0) != child)
		fail("waitpid");
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(stderr, "[native-ram] child status=%#x\n", status);
		return 4;
	}
	for (size_t i = 0; i < BYTES / sizeof(*memory); i += PAGE / sizeof(*memory))
		if (memory[i] != (i ^ UINT64_C(0x41e23c987abc0123)))
			return 5;
	if (munmap((void *)memory, BYTES))
		fail("munmap");
	printf("[native-ram] passed: resident_pages=%lu fork_cow_pages=%lu parent_unchanged=1\n",
	       BYTES / PAGE, BYTES / (16 * PAGE));
	return 0;
}
