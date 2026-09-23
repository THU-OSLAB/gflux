/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t resized, hung_up, continued;
static void caught(int signal)
{
	if (signal == SIGWINCH) resized++;
	if (signal == SIGHUP) hung_up = 1;
	if (signal == SIGCONT) continued = 1;
}

#define CHECK(value) do { if (!(value)) { perror(#value); return 1; } } while (0)

int main(int argc, char **argv)
{
	struct sigaction action = { .sa_handler = caught };
	struct winsize size;
	sigset_t blocked, empty;
	int fd;

	CHECK(argc == 2 && (!strcmp(argv[1], "resize") || !strcmp(argv[1], "hangup")));
	setbuf(stdout, NULL);
	CHECK(isatty(0) && isatty(1) && isatty(2));
	CHECK(!ioctl(0, TIOCGWINSZ, &size) && size.ws_row == 30 && size.ws_col == 100);
	for (fd = 3; fd < 32; fd++) { errno = 0; CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF); }
	sigemptyset(&action.sa_mask);
	CHECK(!sigaction(SIGWINCH, &action, NULL) && !sigaction(SIGHUP, &action, NULL) &&
		!sigaction(SIGCONT, &action, NULL));
	sigemptyset(&blocked); sigemptyset(&empty);
	sigaddset(&blocked, SIGWINCH); sigaddset(&blocked, SIGHUP); sigaddset(&blocked, SIGCONT);
	CHECK(!sigprocmask(SIG_BLOCK, &blocked, NULL));
	printf("TTY_READY initial=30x100 mode=%s\n", argv[1]);
	if (!strcmp(argv[1], "resize")) {
		for (int stage = 1; stage <= 2; stage++) {
			while (resized < stage) sigsuspend(&empty);
			CHECK(!hung_up && !ioctl(0, TIOCGWINSZ, &size));
			CHECK(size.ws_row == (stage == 1 ? 41 : 55) && size.ws_col == (stage == 1 ? 117 : 133));
			CHECK(size.ws_xpixel == 640 && size.ws_ypixel == 480);
			printf("TTY_RESIZED stage=%d rows=%u cols=%u signals=%d\n", stage, size.ws_row, size.ws_col, resized);
		}
		return 29;
	}
	while (!hung_up || !continued) sigsuspend(&empty);
	char byte;
	errno = 0;
	CHECK(read(0, &byte, 1) == 0);
	errno = 0;
	CHECK(write(1, "X", 1) == -1 && errno == EIO);
	errno = 0;
	CHECK(ioctl(0, TIOCGWINSZ, &size) == -1 && errno == EIO);
	fd = open("/work/terminal-result", O_WRONLY | O_CREAT | O_EXCL, 0600);
	CHECK(fd >= 0);
	const char result[] = "SIGHUP=1 SIGCONT=1 read_eof=1 write_eio=1 ioctl_eio=1\n";
	CHECK(write(fd, result, sizeof(result) - 1) == sizeof(result) - 1);
	CHECK(!fsync(fd) && !close(fd));
	return 27;
}
