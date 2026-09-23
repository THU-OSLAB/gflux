// SPDX-License-Identifier: GPL-2.0
/* Ordinary guest application: stdio must retain pipe and binary semantics. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>

#define TOTAL (2U * 1024 * 1024 + 137)
#define CHECK(test) do { if (!(test)) { \
	dprintf(2, "stdio-check:%d: %s errno=%d\n", __LINE__, #test, errno); _exit(100); \
} } while (0)

static void write_all(int fd, const void *data, size_t size)
{
	const unsigned char *cursor = data;
	while (size) {
		ssize_t count = write(fd, cursor, size);
		if (count < 0 && errno == EINTR) continue;
		CHECK(count > 0);
		cursor += count; size -= count;
	}
}

static void terminate(int sig)
{
	(void)sig;
	_exit(25);
}

static void interrupt(int sig)
{
	(void)sig;
	_exit(26);
}

int main(int argc, char **argv)
{
	unsigned char buffer[4096];
	struct stat st;

	CHECK(argc == 2);
	for (int fd = 0; fd < 3; fd++) {
		CHECK(!isatty(fd));
		CHECK(!fstat(fd, &st) && S_ISFIFO(st.st_mode));
	}
	for (int fd = 3; fd < 32; fd++)
		CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
	if (!strcmp(argv[1], "binary")) {
		int epoll = epoll_create1(EPOLL_CLOEXEC);
		struct epoll_event event = { .events = EPOLLIN | EPOLLHUP, .data.fd = 0 };
		size_t offset = 0;
		CHECK(epoll >= 0 && !epoll_ctl(epoll, EPOLL_CTL_ADD, 0, &event));
		for (;;) {
			ssize_t count;
			int ready = epoll_wait(epoll, &event, 1, 10000);
			if (ready < 0 && errno == EINTR) continue;
			CHECK(ready == 1 && (event.events & (EPOLLIN | EPOLLHUP)));
			count = read(0, buffer, 997); /* Deliberately different from transport framing. */
			if (count < 0 && errno == EINTR) continue;
			CHECK(count >= 0);
			if (!count) break;
			for (ssize_t i = 0; i < count; i++)
				CHECK(buffer[i] == (unsigned char)((offset + i) * 37 + 11));
			write_all(1, buffer, count);
			for (ssize_t i = 0; i < count; i++) buffer[i] ^= 0x5a;
			write_all(2, buffer, count);
			offset += count;
		}
		CHECK(offset == TOTAL && !close(epoll));
		return 17;
	}
	if (!strcmp(argv[1], "early-output")) {
		CHECK(!close(1));
		write_all(2, "READY", 5);
		CHECK(read(0, buffer, 1) == 1 && buffer[0] == 'Q');
		write_all(2, "DONE", 4);
		return 23;
	}
	if (!strcmp(argv[1], "broken-output")) {
		CHECK(signal(SIGPIPE, SIG_IGN) != SIG_ERR);
		memset(buffer, 'X', sizeof(buffer));
		for (int i = 0; i < 4096; i++) {
			ssize_t count = write(1, buffer, sizeof(buffer));
			if (count < 0 && errno == EINTR) { i--; continue; }
			if (count < 0 && errno == EPIPE) { write_all(2, "EPIPE", 5); return 24; }
			CHECK(count > 0);
		}
		CHECK(0);
	}
	if (!strcmp(argv[1], "early-input")) {
		CHECK(signal(SIGTERM, terminate) != SIG_ERR && !close(0));
		write_all(1, "CLOSED", 6);
		for (;;) pause();
	}
	if (!strcmp(argv[1], "closed-signal")) {
		CHECK(signal(SIGINT, interrupt) != SIG_ERR);
		CHECK(!close(1) && !close(2));
		for (;;) pause();
	}
	CHECK(0);
}
