/* SPDX-License-Identifier: GPL-2.0 */
/* Guest-only regression: force FP state instructions through shared-page XOL. */
#define _GNU_SOURCE
#include <cpuid.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "XOL xstate failed at line %d\n", __LINE__); exit(2); } } while (0)
#define AREA_BYTES 4096U
#define BUFFER_BYTES (2 * AREA_BYTES)
#define INPUT_OFFSET AREA_BYTES
#define OUTPUT_OFFSET (AREA_BYTES + 16)
#define PKRU_COMPONENT (1U << 9)
static unsigned char *code;
static unsigned int offset;
static void *buffer;
static uint32_t original_pkru;
static const uint64_t pattern[2] = { 0x1357246802461357ULL, 0x8877665544332211ULL };

static uint32_t pkru(void)
{
	uint32_t value;
	__asm__ volatile("rdpkru" : "=a"(value) : "c"(0) : "edx");
	return value;
}

static void begin(void)
{
	CHECK(!mprotect(code, AREA_BYTES, PROT_READ | PROT_WRITE));
	memset(code, 0xcc, AREA_BYTES);
	memset(buffer, 0, BUFFER_BYTES);
	memcpy((char *)buffer + INPUT_OFFSET, pattern, sizeof(pattern));
	offset = 0;
}

static void byte(unsigned char value) { CHECK(offset < AREA_BYTES); code[offset++] = value; }
static void word(uint32_t value) { CHECK(offset + 4 <= AREA_BYTES); memcpy(code + offset, &value, 4); offset += 4; }

static void fp(unsigned char opcode, unsigned char modrm, int rex)
{
	if (rex) byte(0x48);
	byte(0x0f); byte(opcode); byte(modrm);
}

static void xmm(unsigned char opcode, uint32_t displacement)
{
	byte(0xf3); byte(0x0f); byte(opcode); byte(0x87); word(displacement);
}

static void mask(uint32_t value)
{
	byte(0xb8); word(value); byte(0x31); byte(0xd2); /* eax=mask, edx=0 */
}

static void run(void *area)
{
	byte(0xc3);
	CHECK(!mprotect(code, AREA_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC));
	((void (*)(void *))code)(area);
	CHECK(pkru() == original_pkru);
}

static void roundtrip(unsigned char save_opcode, unsigned char save_modrm, int extended, int rex)
{
	begin();
	xmm(0x6f, INPUT_OFFSET); /* movdqu input,xmm0 */
	mask(3 | PKRU_COMPONENT);
	fp(save_opcode, save_modrm, rex);
	byte(0x66); byte(0x0f); byte(0xef); byte(0xc0); /* pxor xmm0,xmm0 */
	fp(0xae, extended ? 0x2f : 0x0f, rex); /* XRSTOR / FXRSTOR [rdi] */
	xmm(0x7f, OUTPUT_OFFSET);
	run(buffer);
	CHECK(!memcmp((char *)buffer + OUTPUT_OFFSET, pattern, sizeof(pattern)));
}

static void rejected(unsigned char opcode, unsigned char modrm, int prefix, int signal,
		     void *area, unsigned int corrupt)
{
	pid_t child;
	int status;

	begin();
	if (corrupt == 1) ((uint64_t *)buffer)[512 / 8] = PKRU_COMPONENT;
	if (corrupt == 2) ((uint32_t *)buffer)[24 / 4] = 1U << 31;
	mask(3);
	if (prefix) byte((unsigned char)prefix);
	fp(opcode, modrm, 0);
	byte(0xc3);
	CHECK(!mprotect(code, AREA_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC));
	child = fork();
	CHECK(child >= 0);
	if (!child) { ((void (*)(void *))code)(area); _exit(9); }
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == signal);
	CHECK(pkru() == original_pkru);
}

int main(void)
{
	unsigned int a, b, c, d, rex;
	uint32_t xcr0, mxcsr;

	__cpuid_count(0xd, 1, a, b, c, d);
	CHECK((a & 3) == 3); /* This target must support XSAVEOPT and XSAVEC. */
	__asm__ volatile("xgetbv" : "=a"(xcr0), "=d"(d) : "c"(0));
	CHECK(!(xcr0 & PKRU_COMPONENT));
	original_pkru = pkru();
	CHECK(original_pkru != 0);
	CHECK(!posix_memalign(&buffer, 64, BUFFER_BYTES));
	code = mmap(NULL, AREA_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(code != MAP_FAILED);
	for (rex = 0; rex < 2; rex++) {
		roundtrip(0xae, 0x07, 0, rex); /* FXSAVE/FXRSTOR */
		roundtrip(0xae, 0x27, 1, rex); /* XSAVE/XRSTOR */
		roundtrip(0xae, 0x37, 1, rex); /* XSAVEOPT/XRSTOR */
		roundtrip(0xc7, 0x27, 1, rex); /* XSAVEC/compacted XRSTOR */
	}
	begin();
	__asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
	((uint32_t *)buffer)[0] = mxcsr ^ (1U << 13);
	((uint32_t *)buffer)[2] = mxcsr;
	fp(0xae, 0x17, 0); /* ldmxcsr [rdi] */
	fp(0xae, 0x5f, 0); byte(4); /* stmxcsr [rdi+4] */
	fp(0xae, 0x57, 0); byte(8); /* restore original MXCSR */
	run(buffer);
	CHECK(((uint32_t *)buffer)[1] == (mxcsr ^ (1U << 13)));
	begin();
	mask(PKRU_COMPONENT); fp(0xae, 0x2f, 0);
	run(buffer); /* Asking XRSTOR to initialize PKRU must not change it. */
	rejected(0xc7, 0x2f, 0, SIGILL, buffer, 0); /* XSAVES is still forbidden. */
	rejected(0xc7, 0x1f, 0, SIGILL, buffer, 0); /* XRSTORS is still forbidden. */
	rejected(0xae, 0xdf, 0xf3, SIGILL, buffer, 0); /* WRGSBASE is still forbidden. */
	rejected(0xc7, 0x27, 0, SIGSEGV, (char *)buffer + 1, 0); /* XSAVEC alignment. */
	rejected(0xc7, 0x27, 0, SIGSEGV, (void *)0x100000UL, 0); /* Shared header is read-only. */
	rejected(0xae, 0x2f, 0, SIGSEGV, buffer, 1); /* Disabled component in XSTATE_BV. */
	rejected(0xae, 0x0f, 0, SIGSEGV, buffer, 2); /* Reserved MXCSR bits. */
	CHECK(!munmap(code, AREA_BYTES));
	free(buffer);
	puts("[native-xol-xstate] passed: roundtrips=8 mxcsr=1 pkru_preserved=1 rejected=7");
	return 0;
}
