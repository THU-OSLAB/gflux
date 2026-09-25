/* SPDX-License-Identifier: GPL-2.0 */
/* Two pinned application threads: remote MM fences and signal roundtrips. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"

#define MM_SAMPLES 128U
#define SIGNAL_SAMPLES 256U
#define MM_ROUNDS (MM_SAMPLES + 2U)
#define SIGNAL_ROUNDS (SIGNAL_SAMPLES + 1U)
#define TOTAL (MM_ROUNDS + SIGNAL_ROUNDS)
#define MAP_BYTES (257UL * 4096)
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal flags must be lock-free");

struct sample { uint64_t ticks, counters[GFLUX_PATH_COUNTER_COUNT]; };
static struct sample sender[TOTAL], receiver[TOTAL];
static atomic_uint ready, done, acknowledged, returned, signal_seen;
static unsigned int cpu_ids[2];
static int stats_fd;
static volatile unsigned char *mapping;

static void failed(const char *what)
{
	fprintf(stderr, "[native-smp-bench] FAILED: %s errno=%d\n", what, errno);
	exit(2);
}
#define CHECK(c, message) do { if (!(c)) failed(message); } while (0)

static uint64_t ticks(void)
{
	unsigned int low, high;
	__asm__ volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
	return (uint64_t)high << 32 | low;
}

static void wait_for(atomic_uint *flag, unsigned int value)
{
	/* The harness also enforces a wall-clock timeout. No syscall or snapshot
	 * inside this loop: the reader keeps the shared mm actively loaded. */
	while (atomic_load_explicit(flag, memory_order_acquire) < value)
		__asm__ volatile("pause" : : : "memory");
}

static void pin(unsigned int cpu)
{
	cpu_set_t mask;
	CPU_ZERO(&mask); CPU_SET(cpu, &mask);
	CHECK(!sched_setaffinity(0, sizeof(mask), &mask), "pin thread");
}

static void snapshot(struct gflux_path_snapshot *data, unsigned int cpu)
{
	memset(data, 0, sizeof(*data));
	if (stats_fd < 0) return;
	CHECK(!ioctl(stats_fd, GFLUX_PATH_STATS_SNAPSHOT, data), "snapshot");
	CHECK(data->version == GFLUX_PATH_STATS_VERSION && data->cpu == cpu, "snapshot version/CPU");
}

static void record(struct sample *sample, const struct gflux_path_snapshot *before,
		   const struct gflux_path_snapshot *after)
{
	unsigned int c;
	if (stats_fd < 0) return;
	for (c = 0; c < GFLUX_PATH_COUNTER_COUNT; c++) {
		CHECK(after->counters[c] >= before->counters[c], "monotonic counters");
		sample->counters[c] = after->counters[c] - before->counters[c];
	}
	CHECK(sample->counters[GFLUX_PATH_SYSCALLS], "observer gate accounting");
	sample->counters[GFLUX_PATH_SYSCALLS]--;
	/* RF-bearing faults/returns legitimately use CONTEXT_RESUME. Keep its
	 * measured count; it is not the retired notification-return operation.
	 */
	CHECK(!sample->counters[GFLUX_PATH_NOTIFY_RETURNS], "no legacy notification return gate");
}

static void signal_handler(int signal)
{
	if (signal == SIGUSR1)
		atomic_fetch_add_explicit(&signal_seen, 1, memory_order_release);
}

static void *reader(void *unused)
{
	struct gflux_path_snapshot before, after;
	unsigned int i;
	(void)unused;
	pin(cpu_ids[1]);
	snapshot(&before, cpu_ids[1]); snapshot(&after, cpu_ids[1]);
	for (i = 0; i < TOTAL; i++) {
		/* Warm remote translations outside the counter window. */
		CHECK(mapping[0] == 17 && mapping[MAP_BYTES - 4096] == 17, "remote mapping contents");
		snapshot(&before, cpu_ids[1]);
		atomic_store_explicit(&ready, i + 1, memory_order_release);
		if (i >= MM_ROUNDS) {
			wait_for(&signal_seen, i - MM_ROUNDS + 1);
			/* Published by ordinary code after the signal handler returned.
			 * The sender's timer stops before either after-snapshot. */
			atomic_store_explicit(&returned, i + 1, memory_order_release);
		}
		wait_for(&done, i + 1);
		CHECK(mapping[0] == 17 && mapping[MAP_BYTES - 4096] == 17, "post-fence mapping contents");
		snapshot(&after, cpu_ids[1]);
		record(&receiver[i], &before, &after);
		if (stats_fd >= 0 && i >= MM_ROUNDS)
			CHECK(receiver[i].counters[GFLUX_PATH_NOTIFICATIONS], "signal notification counted");
		atomic_store_explicit(&acknowledged, i + 1, memory_order_release);
	}
	return NULL;
}

static int compare(const void *a, const void *b)
{
	uint64_t first = *(const uint64_t *)a, second = *(const uint64_t *)b;
	return (first > second) - (first < second);
}

static void report(const char *label, const char *operation, unsigned int start,
		   unsigned int end, unsigned int step)
{
	static const char *const names[GFLUX_PATH_COUNTER_COUNT] = {
		"syscalls", "resume", "exceptions", "notifications", "fences", "switches",
		"tlb_ipis", "notify_ipis", "polls", "faults", "timer_syscalls", "pcid_hits",
		"cr3_flushes", "all_flushes", "notify_sends", "notify_returns"
	};
	uint64_t times[TOTAL], sum = 0, counts[2][GFLUX_PATH_COUNTER_COUNT] = {};
	unsigned int i, n = 0, side, c, remote_tlb_samples = 0, remote_notify_samples = 0;
	unsigned int send_gate_samples = 0;
	for (i = start; i < end; i += step) {
		times[n++] = sender[i].ticks; sum += sender[i].ticks;
		remote_tlb_samples += receiver[i].counters[GFLUX_PATH_TLB_IPIS] != 0;
		remote_notify_samples += receiver[i].counters[GFLUX_PATH_NOTIFICATIONS] != 0;
		send_gate_samples += sender[i].counters[GFLUX_PATH_NOTIFY_SENDS] != 0;
		for (c = 0; c < GFLUX_PATH_COUNTER_COUNT; c++) {
			counts[0][c] += sender[i].counters[c];
			counts[1][c] += receiver[i].counters[c];
		}
	}
	CHECK(n, "nonempty report");
	if (stats_fd >= 0) {
		if (start < MM_ROUNDS) CHECK(remote_tlb_samples, "real remote TLB interrupts observed");
		else {
			CHECK(remote_notify_samples, "real remote signal notifications observed");
			CHECK(send_gate_samples, "real signal send gates observed");
		}
	}
	qsort(times, n, sizeof(times[0]), compare);
	printf("SMPBENCH label=%s op=%s samples=%u sender_cpu=%u receiver_cpu=%u counted=%u"
	       " min=%" PRIu64 " median=%" PRIu64 " p95=%" PRIu64 " max=%" PRIu64 " mean=%" PRIu64
	       " remote_tlb_samples=%u remote_notify_samples=%u send_gate_samples=%u",
	       label, operation, n, cpu_ids[0], cpu_ids[1], stats_fd >= 0,
	       times[0], times[n / 2], times[(n - 1) * 95 / 100], times[n - 1], sum / n,
	       remote_tlb_samples, remote_notify_samples, send_gate_samples);
	if (stats_fd >= 0)
		for (side = 0; side < 2; side++)
			for (c = 0; c < GFLUX_PATH_COUNTER_COUNT; c++)
				printf(" %s_%s=%" PRIu64, side ? "receiver" : "sender", names[c], counts[side][c]);
	putchar('\n');
}

int main(int argc, char **argv)
{
	struct gflux_path_snapshot before, after;
	struct sigaction action = { .sa_handler = signal_handler };
	cpu_set_t allowed;
	pthread_t thread;
	unsigned int cpu, found = 0, i;
	const char *label = argc > 1 ? argv[1] : "native";
	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed), "allowed CPUs");
	for (cpu = 0; cpu < CPU_SETSIZE && found < 2; cpu++)
		if (CPU_ISSET(cpu, &allowed)) cpu_ids[found++] = cpu;
	CHECK(found == 2, "two allowed CPUs required");
	CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGUSR1, &action, NULL), "signal action");
	stats_fd = open("/proc/gflux_path_stats", O_RDONLY | O_CLOEXEC);
	if (argc > 2 && !strcmp(argv[2], "require-stats")) CHECK(stats_fd >= 0, "required counters");
	else CHECK(stats_fd >= 0 || errno == ENOENT, "optional counters");
	mapping = mmap(NULL, MAP_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(mapping != MAP_FAILED, "mapping");
	CHECK(!madvise((void *)mapping, MAP_BYTES, MADV_NOHUGEPAGE), "4K pages");
	for (i = 0; i < MAP_BYTES; i += 4096) mapping[i] = 17;
	/* Volatile writes ensure storage is physically populated before snapshots. */
	for (i = 0; i < sizeof(sender); i += 4096) ((volatile char *)sender)[i] = 0;
	for (i = 0; i < sizeof(receiver); i += 4096) ((volatile char *)receiver)[i] = 0;
	CHECK(!pthread_create(&thread, NULL, reader, NULL), "pthread creation");
	pin(cpu_ids[0]);
	if (stats_fd >= 0) {
		struct gflux_path_snapshot initial;
		CHECK(!ioctl(stats_fd, GFLUX_PATH_STATS_SNAPSHOT, &initial), "snapshot ABI");
		CHECK(initial.version == GFLUX_PATH_STATS_VERSION && initial.cpu == cpu_ids[0], "snapshot CPU/version");
		CHECK(ioctl(stats_fd, _IO('G', 0x7f), &initial) == -1 && errno == ENOTTY, "unknown ioctl rejection");
		CHECK(ioctl(stats_fd, GFLUX_PATH_STATS_SNAPSHOT, NULL) == -1 && errno == EFAULT, "invalid snapshot pointer");
	}
	snapshot(&before, cpu_ids[0]); snapshot(&after, cpu_ids[0]);
	for (i = 0; i < TOTAL; i++) {
		uint64_t begin;
		wait_for(&ready, i + 1);
		snapshot(&before, cpu_ids[0]);
		begin = ticks();
		if (i < MM_ROUNDS) {
			CHECK(!mprotect((void *)mapping, MAP_BYTES,
				       (i & 1) ? PROT_READ | PROT_WRITE : PROT_READ), "remote mprotect");
		} else {
			CHECK(!pthread_kill(thread, SIGUSR1), "pthread signal");
			wait_for(&returned, i + 1);
		}
		sender[i].ticks = ticks() - begin;
		snapshot(&after, cpu_ids[0]);
		record(&sender[i], &before, &after);
		atomic_store_explicit(&done, i + 1, memory_order_release);
		wait_for(&acknowledged, i + 1);
	}
	CHECK(!pthread_join(thread, NULL), "pthread join");
	CHECK(atomic_load(&signal_seen) == SIGNAL_ROUNDS, "exact signal count");
	CHECK(!munmap((void *)mapping, MAP_BYTES), "mapping teardown");
	/* Exclude the first RO/RW pair and first signal from all reported results. */
	report(label, "remote-mprotect-ro-257pages", 2, MM_ROUNDS, 2);
	report(label, "remote-mprotect-rw-257pages", 3, MM_ROUNDS, 2);
	report(label, "pthread-signal-roundtrip", MM_ROUNDS + 1, TOTAL, 1);
	puts("[native-smp-bench] passed: mm_samples=128 signal_samples=256");
	return 0;
}
