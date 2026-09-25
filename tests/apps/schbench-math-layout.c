/* SPDX-License-Identifier: GPL-2.0 */
/* Diagnostic only: execute one extracted, relocation-free do_some_math body
 * at a selected offset in an RX page. Never replace the canonical workload.
 * Build/run on the measurement host. The input must be trusted benchmark code.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static uint64_t stamp(void)
{
	unsigned int lo, hi;
	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return ((uint64_t)hi << 32) | lo;
}

static void fail(const char *what)
{
	perror(what);
	exit(1);
}

int main(int argc, char **argv)
{
	const unsigned long dimension = 104;
	const size_t words = 3 * dimension * dimension;
	unsigned long *data;
	unsigned char body[4096], *page;
	unsigned long offset, rounds;
	uint64_t begin, elapsed, checksum = 0;
	struct timespec start, finish;
	int fd, cpu;
	ssize_t size;
	void (*math)(unsigned long *, unsigned long);

	if (argc != 4) {
		fprintf(stderr, "usage: %s trusted-math.bin offset rounds\n", argv[0]);
		return 2;
	}
	offset = strtoul(argv[2], NULL, 0);
	rounds = strtoul(argv[3], NULL, 0);
	if (offset >= 64 || !rounds || rounds > 1000000)
		return 2;
	fd = open(argv[1], O_RDONLY);
	if (fd < 0)
		fail("open math body");
	size = read(fd, body, sizeof(body));
	close(fd);
	if (size <= 0 || size >= (ssize_t)(sizeof(body) - 64))
		return 2;
	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED)
		fail("mmap");
	memcpy(page + offset, body, size);
	if (mprotect(page, 4096, PROT_READ | PROT_EXEC))
		fail("mprotect");
	int error = posix_memalign((void **)&data, 4096, words * sizeof(*data));
	if (error) {
		errno = error;
		fail("posix_memalign");
	}
	for (size_t i = 0; i < words; i++)
		data[i] = i % 17;
	math = (void (*)(unsigned long *, unsigned long))(page + offset);
	for (int i = 0; i < 16; i++)
		math(data, dimension);
	cpu = sched_getcpu();
	if (clock_gettime(CLOCK_MONOTONIC_RAW, &start))
		fail("clock_gettime");
	begin = stamp();
	for (unsigned long i = 0; i < rounds; i++)
		math(data, dimension);
	elapsed = stamp() - begin;
	if (clock_gettime(CLOCK_MONOTONIC_RAW, &finish))
		fail("clock_gettime");
	if (sched_getcpu() != cpu)
		return 1;
	for (size_t i = 2 * dimension * dimension; i < words; i++)
		checksum += data[i];
	uint64_t ns = (uint64_t)(finish.tv_sec - start.tv_sec) * 1000000000ULL +
		finish.tv_nsec - start.tv_nsec;
	printf("cpu=%d offset=%lu bytes=%zd rounds=%lu ticks_per_matrix=%.2f ns_per_matrix=%.2f checksum=%" PRIu64 "\n",
	       cpu, offset, size, rounds, (double)elapsed / rounds, (double)ns / rounds, checksum);
	free(data);
	munmap(page, 4096);
	return 0;
}
