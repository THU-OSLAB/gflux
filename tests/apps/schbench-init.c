// SPDX-License-Identifier: GPL-2.0
/* PID 1 wrapper for the unmodified AE schbench translation unit.
 * Compile that unit separately with -Dmain=schbench_main and fixed Flux libc.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <unistd.h>

#ifdef SCHBENCH_EXEC_PATH
#include <sys/wait.h>
#endif

#ifdef SCHBENCH_WAKE_QUEUE_AB
#ifndef SCHBENCH_DIAGNOSTICS
#error "wake-queue experiment requires SCHBENCH_DIAGNOSTICS"
#endif
#include <string.h>
#include <sys/wait.h>
#endif

#ifdef SCHBENCH_DIAGNOSTICS
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"

static unsigned long long before[GFLUX_PATH_COUNTER_COUNT];
static unsigned long long after[GFLUX_PATH_COUNTER_COUNT];

static int snapshot(unsigned long long *total)
{
	cpu_set_t saved, one;
	struct gflux_path_snapshot state;
	int fd, cpu, i, status = 0;

	if (sched_getaffinity(0, sizeof(saved), &saved))
		return -1;
	fd = open("/proc/gflux_path_stats", O_RDONLY);
	if (fd < 0)
		return -1;
	for (cpu = 0; cpu < 16; cpu++) {
		CPU_ZERO(&one);
		CPU_SET(cpu, &one);
		if (sched_setaffinity(0, sizeof(one), &one) ||
		    ioctl(fd, GFLUX_PATH_STATS_SNAPSHOT, &state) ||
		    state.version != GFLUX_PATH_STATS_VERSION || state.cpu != (unsigned int)cpu) {
			status = -1;
			break;
		}
		for (i = 0; i < GFLUX_PATH_COUNTER_COUNT; i++)
			total[i] += state.counters[i];
	}
	if (sched_setaffinity(0, sizeof(saved), &saved))
		status = -1;
	close(fd);
	return status;
}
#endif

#ifndef SCHBENCH_SECONDS
#define SCHBENCH_SECONDS "30"
#endif

unsigned int gflux_libc_entry_pkru;
#ifndef SCHBENCH_EXEC_PATH
int schbench_main(int argc, char **argv);
#endif

static int run_once(void)
{
	int status;
#ifdef SCHBENCH_DIAGNOSTICS
	int cpu;
#endif
	char *args[] = {
		"schbench", "-m", "1", "-t", "15", "-r", SCHBENCH_SECONDS,
		"-C", "-M", "0", "-W", "1-15", NULL,
	};

#ifdef SCHBENCH_DIAGNOSTICS
	if (snapshot(before)) {
		perror("schbench diagnostic setup");
		return 1;
	}
#endif
	printf("[gflux-schbench] start: linux_cpus=16 message=0 workers=1-15 "
	       "seconds=%s entry_pkru=%x\n", SCHBENCH_SECONDS, gflux_libc_entry_pkru);
	fflush(NULL);
#ifdef SCHBENCH_EXEC_PATH
	/* Keep the benchmark's original ELF/link layout; the PID1 driver must
	 * not be linked into its .text merely to run it under gFlux.
	 */
	pid_t child = fork();
	if (!child) {
		execv(SCHBENCH_EXEC_PATH, args);
		perror("exec schbench");
		_exit(127);
	}
	if (child < 0 || waitpid(child, &status, 0) != child)
		return 1;
	if (!WIFEXITED(status)) {
		fprintf(stderr, "schbench terminated: wait_status=%x\n", status);
		return 1;
	}
	status = WEXITSTATUS(status);
#else
	status = schbench_main(12, args);
#endif
#ifdef SCHBENCH_DIAGNOSTICS
	if (snapshot(after))
		return 1;
	for (cpu = 0; cpu < GFLUX_PATH_COUNTER_COUNT; cpu++)
		printf("[gflux-schbench] counter=%d delta=%llu\n",
		       cpu, after[cpu] - before[cpu]);
#endif
	printf("[gflux-schbench] complete: status=%d\n", status);
	fflush(NULL);
	return status;
}

#ifdef SCHBENCH_WAKE_QUEUE_AB
#define SCHED_FEATURES "/debug/sched/features"

static int queue_state(void)
{
	char buffer[4096], *token;
	int fd = open(SCHED_FEATURES, O_RDONLY);
	ssize_t size;

	if (fd < 0)
		return -1;
	size = read(fd, buffer, sizeof(buffer) - 1);
	close(fd);
	if (size <= 0 || size == sizeof(buffer) - 1)
		return -1;
	buffer[size] = 0;
	for (token = strtok(buffer, " \n"); token; token = strtok(NULL, " \n")) {
		if (!strcmp(token, "TTWU_QUEUE"))
			return 1;
		if (!strcmp(token, "NO_TTWU_QUEUE"))
			return 0;
	}
	return -1;
}

static int set_queue(int enabled)
{
	const char *setting = enabled ? "TTWU_QUEUE" : "NO_TTWU_QUEUE";
	size_t size = strlen(setting);
	int fd = open(SCHED_FEATURES, O_WRONLY);
	ssize_t written;

	if (fd < 0)
		return -1;
	written = write(fd, setting, size);
	close(fd);
	return written == (ssize_t)size && queue_state() == enabled ? 0 : -1;
}

static int queue_experiment(void)
{
	const int modes[] = { 1, 0, 0, 1, 1, 0 };
	int original, result = 1;
	unsigned int run;

	mkdir("/debug", 0555);
	if (mount("debugfs", "/debug", "debugfs", 0, NULL))
		return 1;
	original = queue_state();
	if (original != 1)
		return 1;
	for (run = 0; run < sizeof(modes) / sizeof(modes[0]); run++) {
		pid_t child;
		int status;

		if (set_queue(modes[run]))
			goto restore;
		printf("[gflux-wake-queue] run=%u enabled=%d begin\n", run, modes[run]);
		fflush(NULL);
		child = fork();
		if (!child)
			_exit(run_once() ? 1 : 0);
		if (child < 0 || waitpid(child, &status, 0) != child ||
		    !WIFEXITED(status) || WEXITSTATUS(status))
			goto restore;
		printf("[gflux-wake-queue] run=%u enabled=%d complete\n", run, modes[run]);
		fflush(NULL);
	}
	result = 0;
restore:
	if (set_queue(original))
		return 1;
	printf("[gflux-wake-queue] restored=%d result=%d\n", original, result);
	fflush(NULL);
	return result;
}
#endif

int main(void)
{
	cpu_set_t allowed;
	int cpu, status;

	if (sched_getaffinity(0, sizeof(allowed), &allowed) ||
	    CPU_COUNT(&allowed) != 16) {
		perror("schbench requires exactly 16 Linux CPUs");
		return 1;
	}
	for (cpu = 0; cpu < 16; cpu++)
		if (!CPU_ISSET(cpu, &allowed))
			return 1;
#ifdef SCHBENCH_DIAGNOSTICS
	mkdir("/proc", 0555);
	if (mount("proc", "/proc", "proc", 0, NULL))
		return 1;
#endif
#ifdef SCHBENCH_WAKE_QUEUE_AB
	status = queue_experiment();
#else
	status = run_once();
#endif
	if (status)
		return status;
	/* Let the runner retain the final report without PID 1 exit panicking. */
	for (;;)
		pause();
}
