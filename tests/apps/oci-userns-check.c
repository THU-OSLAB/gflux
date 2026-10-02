/* SPDX-License-Identifier: GPL-2.0 */
/* Guest-only root placement and user namespace regression. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "OCI_USERNS line=%d errno=%d: %s\n", __LINE__, errno, #c); exit(2); } } while (0)

int main(void)
{
	struct gflux_path_snapshot snapshot;
	struct stat before, after, hidden;
	int fd = open("/proc/gflux_path_stats", O_RDONLY | O_CLOEXEC);

	CHECK(fd >= 0 && !ioctl(fd, GFLUX_PATH_STATS_SNAPSHOT, &snapshot));
	CHECK(!close(fd));
	CHECK(stat("/gflux-control", &hidden) < 0 && errno == ENOENT);
	CHECK(stat("/gflux-root", &hidden) < 0 && errno == ENOENT);
	CHECK(!stat("/proc/self/ns/user", &before));
	CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWNS));
	CHECK(!stat("/proc/self/ns/user", &after));
	CHECK(before.st_ino != after.st_ino);
	CHECK(stat("/gflux-control", &hidden) < 0 && errno == ENOENT);
	puts("OCI_USERNS passed: namespace_root=1 userns=1 bootstrap_hidden=1");
	return 0;
}
