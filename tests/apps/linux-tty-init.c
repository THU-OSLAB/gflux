/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

volatile unsigned int gflux_libc_entry_pkru;
static volatile sig_atomic_t interrupted, resized;

static void failed(const char *what)
{
	if (fprintf(stderr, "[gflux-tty] FAILED: %s errno=%d\n", what, errno) < 0)
		fprintf(stdout, "[gflux-tty] FAILED: %s (stderr unavailable)\n", what);
	_exit(2);
}
#define CHECK(c, m) do { if (!(c)) failed(m); } while (0)

static void on_signal(int signal)
{
	if (signal == SIGINT)
		interrupted++;
	if (signal == SIGWINCH)
		resized++;
}

int main(void)
{
	struct termios normal, raw;
	struct sigaction action = { .sa_handler = on_signal };
	struct winsize size = { .ws_row = 33, .ws_col = 99 }, observed;
	char buffer[64];
	static const unsigned char raw_input[] = { 1, 3, 4, 127 };
	int sync[2], status;
	pid_t child, coordinator;
	size_t count;

	setbuf(stdout, NULL);
	setbuf(stderr, NULL);
	CHECK(gflux_libc_entry_pkru == 0xffffffe3U, "MPK entry domain");
	CHECK(isatty(0) && isatty(1) && isatty(2), "stdio TTY");
	/* Like an ordinary Linux init, userspace establishes its own session;
	 * the kernel only opens /dev/console for initial standard descriptors. */
	CHECK(setsid() >= 0 && !ioctl(0, TIOCSCTTY, 1), "init controlling TTY");
	CHECK(tcgetpgrp(0) == getpgrp(), "controlling TTY foreground group");
	CHECK(!tcgetattr(0, &normal), "tcgetattr");
	CHECK((normal.c_lflag & (ICANON | ISIG | ECHO)) == (ICANON | ISIG | ECHO), "Linux line discipline");
	CHECK(!sigemptyset(&action.sa_mask), "signal mask");
	CHECK(!sigaction(SIGINT, &action, NULL), "SIGINT handler");
	CHECK(!sigaction(SIGWINCH, &action, NULL), "SIGWINCH handler");
	CHECK(!ioctl(0, TIOCSWINSZ, &size) && !ioctl(0, TIOCGWINSZ, &observed), "window ioctls");
	CHECK(observed.ws_row == 33 && observed.ws_col == 99 && resized, "window size and SIGWINCH");
	puts("[gflux-tty] CANON READY");
	CHECK(read(0, buffer, sizeof(buffer)) == 16 && !memcmp(buffer, "gflux tty input\n", 16), "canonical input");
	puts("[gflux-tty] EOF READY");
	CHECK(read(0, buffer, sizeof(buffer)) == 0, "canonical Ctrl-D");
	raw = normal;
	cfmakeraw(&raw);
	CHECK(!tcsetattr(0, TCSANOW, &raw), "raw mode");
	puts("[gflux-tty] RAW READY");
	count = 0;
	while (count < sizeof(raw_input)) {
		ssize_t got = read(0, buffer + count, sizeof(raw_input) - count);
		CHECK(got > 0, "raw input progress");
		count += got;
	}
	CHECK(!memcmp(buffer, raw_input, sizeof(raw_input)), "raw control bytes");
	CHECK(!tcsetattr(0, TCSANOW, &normal), "restore canonical mode");
	puts("[gflux-tty] INT READY");
	CHECK(read(0, buffer, sizeof(buffer)) == -1 && errno == EINTR && interrupted == 1, "Ctrl-C delivery");

	CHECK(signal(SIGTTOU, SIG_IGN) != SIG_ERR, "parent background control");
	/* A global PID-1 parent makes its child's group orphaned in Linux.
	 * Keep init as reaper; an ordinary session member owns the test job. */
	coordinator = fork();
	CHECK(coordinator >= 0, "job coordinator fork");
	if (coordinator) {
		CHECK(waitpid(coordinator, &status, 0) == coordinator && WIFEXITED(status) && !WEXITSTATUS(status), "coordinator reap");
		CHECK(!tcsetpgrp(0, getpgrp()), "init foreground recovery");
		puts("[gflux-tty] passed: controlling_tty=1 canonical=1 raw=1 eof=1 sigint=1 job_control=1 winsize=1 mpk=1");
		for (;;)
			pause();
	}
	CHECK(!setpgid(0, 0) && !tcsetpgrp(0, getpgrp()), "coordinator foreground group");
	CHECK(!pipe(sync), "synchronization pipe");
	child = fork();
	CHECK(child >= 0, "job fork");
	if (!child) {
		close(sync[1]);
		CHECK(!setpgid(0, 0), "child group");
		CHECK(signal(SIGTSTP, SIG_DFL) != SIG_ERR, "child stop disposition");
		CHECK(read(sync[0], buffer, 1) == 1, "child foreground rendezvous");
		puts("[gflux-tty] STOP READY");
		if (read(0, buffer, sizeof(buffer)) < 0)
			failed("unexpected child read completion");
		_exit(3);
	}
	close(sync[0]);
	CHECK(!setpgid(child, child), "parent child group");
	CHECK(!tcsetpgrp(0, child), "foreground child");
	CHECK(write(sync[1], "x", 1) == 1, "release child");
	close(sync[1]);
	CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTSTP,
	      "Ctrl-Z foreground stop");
	CHECK(!tcsetpgrp(0, getpgrp()), "restore foreground parent");
	CHECK(!kill(child, SIGTERM) && !kill(child, SIGCONT), "terminate stopped job");
	CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM, "job reap");
	_exit(0);
}
