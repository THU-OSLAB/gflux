/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "XOL ops failed at line %d\n", __LINE__); exit(2); } } while (0)
static _Atomic unsigned int counter;
static unsigned int (*cmpxchg_code)(_Atomic unsigned int *, unsigned int, unsigned int);
static void (*add_code)(_Atomic unsigned int *);
static unsigned int add_mode;
static unsigned int cpu_ids[2];

static unsigned char *publish(const unsigned char *bytes, size_t size)
{
	unsigned char *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
				  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(code != MAP_FAILED && size <= 4096);
	memset(code, 0xcc, 4096); memcpy(code, bytes, size);
	CHECK(!mprotect(code, 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
	return code;
}

static void vector_test(void)
{
	static const unsigned char bytes[] = {
		0xc5, 0xfe, 0x6f, 0x07,             /* vmovdqu [rdi],ymm0 */
		0xc5, 0xfd, 0x74, 0x07,             /* vpcmpeqb [rdi],ymm0,ymm0 */
		0xc5, 0xfd, 0xd7, 0xc0,             /* vpmovmskb ymm0,eax */
		0xc5, 0xf8, 0x77,                   /* vzeroupper: not legacy JA */
		0xc5, 0xfe, 0x7f, 0x47, 0x20,       /* vmovdqu ymm0,[rdi+32] */
		0xc5, 0xf9, 0xef, 0xc0,             /* vpxor xmm0,xmm0,xmm0: not OUT */
		0xc5, 0xfe, 0x7f, 0x47, 0x40,       /* vmovdqu ymm0,[rdi+64] */
		0xc3,
	};
	unsigned char *code = publish(bytes, sizeof(bytes));
	unsigned char data[96];
	unsigned int (*run)(void *) = (void *)code;
	unsigned int i;

	for (i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(i + 1);
	CHECK(run(data) == UINT32_MAX);
	for (i = 0; i < 32; i++) CHECK(data[32 + i] == (i < 16 ? 255 : 0));
	for (i = 0; i < 32; i++) CHECK(data[64 + i] == 0);
	CHECK(!munmap(code, 4096));
	/* RIP-relative vector load must use the relocated original address. */
	unsigned char relative[96] = {
		0xc5, 0xfe, 0x6f, 0x05, 56, 0, 0, 0,
		0xc5, 0xfe, 0x7f, 0x07, 0xc5, 0xf8, 0x77, 0xc3,
	};
	for (i = 0; i < 32; i++) relative[64 + i] = (unsigned char)(i + 17);
	code = publish(relative, sizeof(relative));
	((void (*)(void *))code)(data);
	CHECK(!memcmp(data, relative + 64, 32));
	CHECK(!munmap(code, 4096));
	/* Map 0f38 opcode 9c is VFNMADD132PS, never legacy PUSHF. */
	static const unsigned char fma[] = {
		0xc5, 0xf8, 0x10, 0x07,
		0xc4, 0xe2, 0x79, 0x9c, 0xc0,
		0xc5, 0xf8, 0x11, 0x07, 0xc5, 0xf8, 0x77, 0xc3,
	};
	uint32_t values[4] = { 0x40000000, 0x40000000, 0x40000000, 0x40000000 }; /* 2.0 */
	CHECK(__builtin_cpu_supports("fma"));
	code = publish(fma, sizeof(fma));
	((void (*)(void *))code)(values);
	for (i = 0; i < 4; i++) CHECK(values[i] == 0xc0000000); /* -(2*2)+2 = -2.0 */
	CHECK(!munmap(code, 4096));
}

static void *worker(void *argument)
{
	unsigned int which = (uintptr_t)argument, i;
	cpu_set_t mask;
	CPU_ZERO(&mask); CPU_SET(cpu_ids[which], &mask);
	CHECK(!sched_setaffinity(0, sizeof(mask), &mask));
	for (i = 0; i < 1000; i++) {
		unsigned int expected;
		if (add_mode) { add_code(&counter); continue; }
		do { expected = atomic_load_explicit(&counter, memory_order_relaxed); }
		while (cmpxchg_code(&counter, expected, expected + 1) != expected);
	}
	return NULL;
}

int main(void)
{
	static const unsigned char locked[] = { 0x89, 0xf0, 0xf0, 0x0f, 0xb1, 0x17, 0xc3 };
	static const unsigned char add[] = { 0xf0, 0x83, 0x07, 1, 0xc3 };
	static const unsigned char invalid[] = { 0xf0, 0x0f, 0xb1, 0xc0, 0xc3 };
	unsigned char *code;
	pthread_t threads[2];
	cpu_set_t allowed;
	unsigned int cpu, found = 0;
	pid_t child;
	int status;

	CHECK(__builtin_cpu_supports("avx2"));
	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed));
	for (cpu = 0; cpu < CPU_SETSIZE && found < 2; cpu++)
		if (CPU_ISSET(cpu, &allowed)) cpu_ids[found++] = cpu;
	CHECK(found == 2);
	vector_test();
	code = publish(locked, sizeof(locked));
	cmpxchg_code = (void *)code;
	CHECK(!pthread_create(&threads[0], NULL, worker, (void *)0));
	CHECK(!pthread_create(&threads[1], NULL, worker, (void *)1));
	CHECK(!pthread_join(threads[0], NULL) && !pthread_join(threads[1], NULL));
	CHECK(atomic_load(&counter) == 2000);
	CHECK(!munmap(code, 4096));
	atomic_store(&counter, 0); add_mode = 1;
	code = publish(add, sizeof(add)); add_code = (void *)code;
	CHECK(!pthread_create(&threads[0], NULL, worker, (void *)0));
	CHECK(!pthread_create(&threads[1], NULL, worker, (void *)1));
	CHECK(!pthread_join(threads[0], NULL) && !pthread_join(threads[1], NULL));
	CHECK(atomic_load(&counter) == 2000);
	CHECK(!munmap(code, 4096));
	code = publish(invalid, sizeof(invalid));
	child = fork(); CHECK(child >= 0);
	if (!child) { ((void (*)(void))code)(); _exit(9); }
	CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGILL);
	CHECK(!munmap(code, 4096));
	puts("[native-xol-ops] passed: vex_maps=2 ymm_effects=1 rip_relative=1 atomic_increments=4000 invalid_lock_rejected=1");
	return 0;
}
