/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static void failure(const char *what)
{
	fprintf(stderr, "[gflux-path] FAILED: %s errno=%d\n", what, errno);
	exit(2);
}
#define CHECK(value, what) do { if (!(value)) failure(what); } while (0)

static void masked(const char *path)
{
	char byte;
	int fd = open(path, O_RDONLY);
	CHECK(fd >= 0 && read(fd, &byte, 1) == 0 && !close(fd), "masked file has no original bytes");
}

static void readonly(const char *path, int create)
{
	int fd = open(path, O_WRONLY | (create ? O_CREAT | O_EXCL : 0), 0600);
	CHECK(fd < 0 && errno == EROFS, path);
}

int main(int argc, char **argv)
{
	char bytes[64] = {};
	struct stat st;
	DIR *dir;
	int fd;
	int all_readonly = argc == 2 && !strcmp(argv[1], "--all");

	masked("/policy/secret-file");
	masked("/policy/mask-link");
	dir = opendir("/policy/secret-dir");
	CHECK(!dir && errno == EACCES, "masked directory inaccessible");
	CHECK(stat("/policy/secret-dir/inside", &st) < 0 && errno == EACCES, "masked child inaccessible");
	readonly("/policy/readonly-file", 0);
	readonly("/policy/ro-link", 0);
	readonly("/policy/readonly/existing", 0);
	readonly("/policy/readonly/new", 1);
	readonly("/policy/readonly/nested/new", 1);
	fd = open("/policy/readonly-file", O_RDONLY);
	CHECK(fd >= 0 && read(fd, bytes, sizeof(bytes)) == 9 && !memcmp(bytes, "readable\n", 9) && !close(fd),
	      "readonly still readable");
	if (all_readonly) {
		readonly("/policy/writable/gflux-path-result", 1);
	} else {
		fd = open("/policy/writable/gflux-path-result", O_CREAT | O_EXCL | O_RDWR, 0600);
		CHECK(fd >= 0 && write(fd, "ok", 2) == 2 && !close(fd) &&
		      !unlink("/policy/writable/gflux-path-result"), "writable sibling unchanged");
	}
	CHECK(stat("/absent-optional-path", &st) < 0 && errno == ENOENT, "missing policy not created");
	CHECK(umount("/policy/secret-file") == -1 && errno == EPERM, "cannot remove mask without SYS_ADMIN");
	printf("[gflux-path] passed: masked_file=1 masked_dir=1 symlink=1 readonly=1 recursive=1 sibling_rw=%d root_ro=%d missing=1 no_unmount=1\n", !all_readonly, all_readonly);
	return 0;
}
