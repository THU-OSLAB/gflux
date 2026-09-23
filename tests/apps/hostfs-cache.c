// SPDX-License-Identifier: GPL-2.0
/* Ordinary OCI program, not a kernel selftest. /tmp is a dedicated export. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096
#define CHECK(test) do { if (!(test)) { \
	fprintf(stderr, "hostfs-cache:%d: %s errno=%d\n", __LINE__, #test, errno); \
	exit(1); } } while (0)

int main(int argc, char **argv)
{
	char initial[2 * PAGE], byte;
	volatile char *map, *alias;
	int fd, status;
	pid_t child;

	CHECK(argc == 2);
	setvbuf(stdout, NULL, _IONBF, 0);
	if (!strcmp(argv[1], "immutable")) {
		fd = open("/tmp/result.bin", O_RDONLY);
		CHECK(fd >= 0);
		map = mmap(NULL, 2 * PAGE, PROT_READ, MAP_SHARED, fd, 0);
		CHECK(map != MAP_FAILED && map[0] == 'X' && map[PAGE] == 'Z');
		CHECK(open("/tmp/result.bin", O_WRONLY) == -1 && errno == EROFS);
		CHECK(mmap(NULL, PAGE, PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EACCES);
		CHECK(!munmap((void *)map, 2 * PAGE) && !close(fd));
		puts("[hostfs-cache] passed: immutable=1 shared_read=1 write_denied=1");
		return 0;
	}
	CHECK(!strcmp(argv[1], "mutable") || !strcmp(argv[1], "exclusive"));
	fd = open("/tmp/cache.bin", O_CREAT | O_TRUNC | O_RDWR, 0600);
	CHECK(fd >= 0);
	memset(initial, 'A', PAGE);
	memset(initial + PAGE, 'B', PAGE);
	CHECK(write(fd, initial, sizeof(initial)) == sizeof(initial) && !fsync(fd));
	map = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (!strcmp(argv[1], "mutable")) {
		CHECK(map == MAP_FAILED && errno == ENODEV);
		CHECK(!close(fd));
		puts("[hostfs-cache] passed: mutable=1 shared_mmap_denied=1");
		return 0;
	}
	CHECK(map != MAP_FAILED && map[0] == 'A' && map[PAGE] == 'B');
	alias = mmap(NULL, 2 * PAGE, PROT_READ, MAP_SHARED, fd, 0);
	CHECK(alias != MAP_FAILED);
	map[0] = 'X';
	CHECK(!msync((void *)map, 2 * PAGE, MS_SYNC));
	CHECK(alias[0] == 'X' && pread(fd, &byte, 1, 0) == 1 && byte == 'X');
	child = fork();
	CHECK(child >= 0);
	if (!child) {
		map[PAGE] = 'Y';
		CHECK(!msync((void *)map, 2 * PAGE, MS_SYNC) && !fsync(fd));
		_exit(0);
	}
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
	CHECK(map[PAGE] == 'Y' && alias[PAGE] == 'Y');
	CHECK(!ftruncate(fd, PAGE));
	child = fork();
	CHECK(child >= 0);
	if (!child) {
		byte = map[PAGE];
		_exit(byte ? 2 : 3);
	}
	CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
	CHECK(!ftruncate(fd, 2 * PAGE));
	CHECK(map[PAGE] == 0 && alias[PAGE] == 0);
	CHECK(pwrite(fd, "Z", 1, PAGE) == 1 && map[PAGE] == 'Z' && alias[PAGE] == 'Z');
	CHECK(!rename("/tmp/cache.bin", "/tmp/result.bin"));
	CHECK(!link("/tmp/result.bin", "/tmp/alias.bin") && !unlink("/tmp/alias.bin"));
	CHECK(!msync((void *)map, 2 * PAGE, MS_SYNC) && !fsync(fd));
	CHECK(!munmap((void *)alias, 2 * PAGE) && !munmap((void *)map, 2 * PAGE));
	CHECK(!close(fd));
	puts("[hostfs-cache] passed: exclusive=1 shared_alias=1 fork=1 msync=1 fsync=1 truncate_sigbus=1 extend_zero=1 rename_link_unlink=1");
	return 0;
}
