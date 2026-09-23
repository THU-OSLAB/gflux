/* SPDX-License-Identifier: GPL-2.0 */
/* End-to-end one-shot timer wakeup lateness on one pinned worker. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <time.h>

#define WARMUP 64U
#define SAMPLES 512U
#define DEFAULT_PERIOD_NS 100000L

static int compare(const void *left, const void *right)
{
	int64_t a = *(const int64_t *)left, b = *(const int64_t *)right;
	return (a > b) - (a < b);
}

static int64_t nanoseconds(struct timespec time)
{
	return (int64_t)time.tv_sec * 1000000000LL + time.tv_nsec;
}

int main(int argc, char **argv)
{
	int64_t samples[SAMPLES];
	cpu_set_t allowed, one;
	const char *label = argc > 1 ? argv[1] : "native";
	long period_ns = argc > 2 ? strtol(argv[2], NULL, 10) : DEFAULT_PERIOD_NS;
	unsigned int i, cpu;
	if (period_ns <= 0 || period_ns >= 1000000000L) return 2;

	if (sched_getaffinity(0, sizeof(allowed), &allowed)) {
		perror("sched_getaffinity");
		return 2;
	}
	for (cpu = 0; cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &allowed); cpu++)
		;
	if (cpu == CPU_SETSIZE) return 2;
	CPU_ZERO(&one);
	CPU_SET(cpu, &one);
	if (sched_setaffinity(0, sizeof(one), &one)) {
		perror("sched_setaffinity");
		return 2;
	}
	if (prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL)) {
		perror("PR_SET_TIMERSLACK");
		return 2;
	}

	for (i = 0; i < WARMUP + SAMPLES; i++) {
		struct timespec deadline, actual;
		int error;
		if (clock_gettime(CLOCK_MONOTONIC, &deadline)) {
			perror("clock_gettime");
			return 2;
		}
		deadline.tv_nsec += period_ns;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}
		error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL);
		if (error) {
			fprintf(stderr, "clock_nanosleep: %d\n", error);
			return 2;
		}
		if (clock_gettime(CLOCK_MONOTONIC, &actual)) {
			perror("clock_gettime");
			return 2;
		}
		if (i >= WARMUP) samples[i - WARMUP] = nanoseconds(actual) - nanoseconds(deadline);
	}
	qsort(samples, SAMPLES, sizeof(samples[0]), compare);
	printf("TIMERBENCH label=%s samples=%u period_ns=%ld cpu=%u min_ns=%" PRId64
	       " median_ns=%" PRId64 " p95_ns=%" PRId64 " p99_ns=%" PRId64
	       " max_ns=%" PRId64 "\n", label, SAMPLES, period_ns, cpu,
	       samples[0], samples[SAMPLES / 2], samples[(SAMPLES - 1) * 95 / 100],
	       samples[(SAMPLES - 1) * 99 / 100], samples[SAMPLES - 1]);
	return 0;
}
