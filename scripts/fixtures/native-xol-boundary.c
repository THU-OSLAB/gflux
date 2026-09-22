/* SPDX-License-Identifier: GPL-2.0 */
/* An instruction starts on certified RX and ends on a different XOL/NX page. */
#define _GNU_SOURCE
#include <signal.h>
#include <linux/memfd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE_BYTES 4096U
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "XOL boundary failed at line %d\n", __LINE__); exit(2); } } while (0)

static void timed_out(int signal)
{
	(void)signal;
	const char text[] = "[native-xol-boundary] timed out\n";
	ssize_t ignored = write(2, text, sizeof(text) - 1);
	(void)ignored;
	_exit(124);
}

static unsigned char *pages(void)
{
	unsigned char *code = mmap(NULL, 2 * PAGE_BYTES, PROT_READ | PROT_WRITE,
				  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(code != MAP_FAILED);
	memset(code, 0x90, 2 * PAGE_BYTES);
	return code;
}

static void expect_signal(void *entry, int expected)
{
	int status;
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) { alarm(2); ((void (*)(void))entry)(); _exit(9); }
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == expected);
}

int main(void)
{
	unsigned int head, round;
	CHECK(signal(SIGALRM, timed_out) != SIG_ERR);
	for (head = 1; head <= 4; head++) {
		unsigned char *code = pages(), *entry = code + PAGE_BYTES - head;
		uint32_t value = 42;
		entry[0] = 0xb8; memcpy(entry + 1, &value, sizeof(value)); entry[5] = 0xc3;
		CHECK(!mprotect(code, 2 * PAGE_BYTES, PROT_READ | PROT_EXEC));
		CHECK(!mprotect(code + PAGE_BYTES, PAGE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC));
		alarm(2);
		for (round = 0; round < 100; round++) CHECK(((int (*)(void))entry)() == 42);
		alarm(0);
		/* A readable but non-executable continuation is still a violation. */
		CHECK(!mprotect(code + PAGE_BYTES, PAGE_BYTES, PROT_READ | PROT_WRITE));
		expect_signal(entry, SIGSEGV);
		CHECK(!munmap(code, 2 * PAGE_BYTES));
	}
	/* Same RX VMA, but only its second PTE loses its admission on refault.
	 * Cover both absent and already-data-prefaulted NX continuation pages.
	 */
	unsigned char *contents = pages();
	uint32_t answer = 42;
	contents[PAGE_BYTES - 1] = 0xb8;
	memcpy(contents + PAGE_BYTES, &answer, sizeof(answer));
	contents[PAGE_BYTES + 4] = 0xc3;
	int fd = syscall(SYS_memfd_create, "xol-boundary", MFD_CLOEXEC | MFD_EXEC);
	CHECK(fd >= 0 && write(fd, contents, 2 * PAGE_BYTES) == 2 * PAGE_BYTES);
	CHECK(!munmap(contents, 2 * PAGE_BYTES));
	unsigned char *file = mmap(NULL, 2 * PAGE_BYTES, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
	CHECK(file != MAP_FAILED);
	CHECK(((int (*)(void))(file + PAGE_BYTES - 1))() == 42);
	for (head = 0; head < 2; head++) {
		/* Executable MADV_DONTNEED is intentionally refused by the existing
		 * rewrite policy. File truncation invalidates this second page via
		 * the real VFS/PTE lifecycle without changing the first page.
		 */
		unsigned char ret = 0xc3;
		CHECK(!ftruncate(fd, PAGE_BYTES) && !ftruncate(fd, 2 * PAGE_BYTES));
		CHECK(pwrite(fd, &answer, sizeof(answer), PAGE_BYTES) == sizeof(answer));
		CHECK(pwrite(fd, &ret, 1, PAGE_BYTES + 4) == 1);
		if (head) CHECK(*(volatile unsigned char *)(file + PAGE_BYTES) == 42);
		alarm(2);
		for (round = 0; round < 100; round++) CHECK(((int (*)(void))(file + PAGE_BYTES - 1))() == 42);
		alarm(0);
	}
	CHECK(!munmap(file, 2 * PAGE_BYTES) && !close(fd));
	/* Publish a safe UD2 across the boundary, then change only the writable
	 * XOL second page to complete WRPKRU. The RX first page stays untouched.
	 */
	unsigned char *code = pages(), *entry = code + PAGE_BYTES - 7;
	static const unsigned char prefix[] = { 0x31, 0xc0, 0x31, 0xc9, 0x31, 0xd2, 0x0f };
	memcpy(entry, prefix, sizeof(prefix));
	code[PAGE_BYTES] = 0x0b; code[PAGE_BYTES + 1] = 0xc3;
	CHECK(!mprotect(code, 2 * PAGE_BYTES, PROT_READ | PROT_EXEC));
	CHECK(!mprotect(code + PAGE_BYTES, PAGE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC));
	code[PAGE_BYTES] = 0x01; code[PAGE_BYTES + 1] = 0xef; code[PAGE_BYTES + 2] = 0xc3;
	expect_signal(entry, SIGILL);
	CHECK(!munmap(code, 2 * PAGE_BYTES));
	puts("[native-xol-boundary] passed: mixed_page_calls=400 refault_page_calls=200 nonexec_rejected=4 cross_page_wrpkru_rejected=1");
	return 0;
}
