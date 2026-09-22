/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "XOL branch failed at line %d\n", __LINE__); exit(2); } } while (0)
static __attribute__((noinline)) int target(void) { return 42; }

static unsigned char *code_page(void)
{
	/* A shared executable VMA must use checked XOL, not private ELF admission. */
	void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
			 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(page != MAP_FAILED);
	memset(page, 0xcc, 4096);
	return page;
}

static void check_branch(unsigned int high, unsigned int call, unsigned int memory)
{
	unsigned char *code = code_page();
	uintptr_t destination = (uintptr_t)target;
	unsigned int offset = 0;
	int (*run)(void) = (void *)code;

	fprintf(stderr, "[native-xol-branch] case high=%u call=%u memory=%u\n", high, call, memory);
	if (memory) {
		/* RIP-relative memory operand at offset 32, instruction length 7. */
		unsigned char branch[] = { 0x3e, 0xff, call ? 0x15 : 0x25, 25, 0, 0, 0 };
		memcpy(code, branch, sizeof(branch));
		memcpy(code + 32, &destination, sizeof(destination));
		offset = sizeof(branch);
	} else {
		code[offset++] = high ? 0x49 : 0x48; /* movabs target, r11 / rax */
		code[offset++] = high ? 0xbb : 0xb8;
		memcpy(code + offset, &destination, sizeof(destination));
		offset += sizeof(destination);
		code[offset++] = 0x3e;
		if (high) code[offset++] = 0x41;
		code[offset++] = 0xff;
		code[offset++] = (call ? 0xd0 : 0xe0) | (high ? 3 : 0);
	}
	if (call) {
		const unsigned char after[] = { 0x83, 0xc0, 1, 0xc3 }; /* add eax,1; ret */
		memcpy(code + offset, after, sizeof(after));
	}
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
	CHECK(run() == (call ? 43 : 42));
	CHECK(!munmap(code, 4096));
}

static void check_rejected(const volatile unsigned char *bytes, size_t length)
{
	unsigned char *code = code_page();
	pid_t child;
	int status;
	size_t i;

	for (i = 0; i < length; i++) code[i] = bytes[i];
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
	child = fork();
	CHECK(child >= 0);
	if (!child) {
		((void (*)(void))code)();
		_exit(9);
	}
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGILL);
	CHECK(!munmap(code, 4096));
}

static void check_syscall_gate(unsigned int notrack)
{
	unsigned char *code = code_page();
	/* Existing public Flux libc ABI, guest-only. */
	uintptr_t destination = *(const volatile uintptr_t *)0x100000UL;
	unsigned int nr = SYS_getpid, offset = 0, i;
	long (*run)(void) = (void *)code;
	long expected = getpid();

	code[offset++] = 0xbf; /* mov syscall number, edi (Flux C-call ABI) */
	memcpy(code + offset, &nr, sizeof(nr)); offset += sizeof(nr);
	code[offset++] = 0x48; code[offset++] = 0xb8;
	memcpy(code + offset, &destination, sizeof(destination)); offset += sizeof(destination);
	if (notrack) code[offset++] = 0x3e;
	code[offset++] = 0xff; code[offset++] = 0xd0; code[offset++] = 0xc3;
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
	for (i = 0; i < 100; i++) CHECK(run() == expected);
	CHECK(!munmap(code, 4096));
}

int main(int argc, char **argv)
{
	/* Keep deliberate forbidden bytes out of compiler-generated immediates. */
	static const volatile unsigned char wrpkru[] = { 0x3e, 0x0f, 0x01, 0xef };
	static const volatile unsigned char far_branch[] = { 0x3e, 0xff, 0xd8 };
	static const volatile unsigned char lock_branch[] = { 0x3e, 0xf0, 0xff, 0xe0 };
	unsigned int call;

	if (argc == 2 && !strcmp(argv[1], "gate-only")) {
		check_syscall_gate(0);
		check_syscall_gate(1);
		puts("[native-xol-branch] syscall gate passed: plain=100 notrack=100");
		return 0;
	}
	CHECK(argc == 1);
	for (call = 0; call < 2; call++) {
		check_branch(0, call, 0);
		check_branch(1, call, 0);
		check_branch(0, call, 1);
	}
	check_rejected(wrpkru, sizeof(wrpkru));
	check_rejected(far_branch, sizeof(far_branch));
	check_rejected(lock_branch, sizeof(lock_branch));
	check_syscall_gate(0);
	check_syscall_gate(1);
	puts("[native-xol-branch] passed: notrack_jmp=3 notrack_call=3 rejected=3 syscall_gate_calls=200");
	return 0;
}
