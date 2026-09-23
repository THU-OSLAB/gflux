/* SPDX-License-Identifier: GPL-2.0 */
/* Private env/init control frames. Guest Linux owns all terminal semantics.
 * 12 bytes: opcode, three zero bytes, eight little-endian payload bytes.
 * RESIZE: row/col/xpixel/ypixel u16; HANGUP: zero; SIGNAL: u32 then zero.
 */
#define TERMINAL_HELLO 0xa7
#define TERMINAL_RESIZE 1
#define TERMINAL_HANGUP 2
#define TERMINAL_SIGNAL 3
#define TERMINAL_FRAME 12

static int terminal_port = -1;
static int terminal_fd = -1;

static void open_terminal_port(void)
{
	static const char *const names[] = { "gflux.terminal" };
	unsigned int device;

	open_virtio_ports(names, &terminal_port, 1, TERMINAL_HELLO);
	/* /dev/console is a redirected console file. Open its actual tty so
	 * vhangup gives application fds the normal hung_up_tty_fops semantics.
	 * TIOCGDEV supplies the kernel's new_encode_dev value; no fixed major.
	 */
	REQUIRE(!ioctl(0, TIOCGDEV, &device), "terminal device identity");
	REQUIRE(!mknod("/gflux-terminal", S_IFCHR | 0600, makedev(major(device), minor(device))), "terminal device node");
	terminal_fd = open("/gflux-terminal", O_RDWR | O_NOCTTY | O_CLOEXEC | O_NOFOLLOW);
	REQUIRE(terminal_fd >= 0 && !unlink("/gflux-terminal"), "terminal device open");
}

static unsigned int terminal_u16(const unsigned char *value)
{
	return (unsigned int)value[0] | (unsigned int)value[1] << 8;
}

static int terminal_wait(pid_t child)
{
	unsigned char frame[TERMINAL_FRAME];
	size_t have = 0;
	int hung_up = 0, status, pidfd = syscall(SYS_pidfd_open, child, 0);
	struct pollfd fds[2] = {
		{ .fd = terminal_port, .events = POLLIN },
		{ .fd = pidfd, .events = POLLIN },
	};

	REQUIRE(pidfd >= 0, "terminal child pidfd");
	for (;;) {
		if (poll(fds, 2, -1) < 0) { REQUIRE(errno == EINTR, "terminal control poll"); continue; }
		if (fds[1].revents & POLLIN) {
			REQUIRE(waitpid(child, &status, 0) == child, "terminal child wait");
			break;
		}
		if (fds[0].revents & POLLIN) {
			ssize_t got = read(terminal_port, frame + have, sizeof(frame) - have);
			if (got > 0) have += got;
			else REQUIRE(got < 0 && (errno == EAGAIN || errno == EINTR), "terminal control read");
			if (have == sizeof(frame)) {
				REQUIRE(!frame[1] && !frame[2] && !frame[3], "terminal control reserved bytes");
				if (frame[0] == TERMINAL_RESIZE) {
					struct winsize size = { .ws_row = terminal_u16(frame + 4),
						.ws_col = terminal_u16(frame + 6), .ws_xpixel = terminal_u16(frame + 8),
						.ws_ypixel = terminal_u16(frame + 10) };
					REQUIRE(size.ws_row && size.ws_col, "terminal resize dimensions");
					REQUIRE(hung_up || !ioctl(terminal_fd, TIOCSWINSZ, &size), "terminal resize");
				} else if (frame[0] == TERMINAL_HANGUP) {
					for (unsigned int i = 4; i < sizeof(frame); i++) REQUIRE(!frame[i], "terminal hangup payload");
					REQUIRE(hung_up || !ioctl(terminal_fd, TIOCVHANGUP), "terminal hangup");
					hung_up = 1;
				} else {
					REQUIRE(frame[0] == TERMINAL_SIGNAL && frame[4] && frame[4] <= 64, "terminal signal number");
					for (unsigned int i = 5; i < sizeof(frame); i++) REQUIRE(!frame[i], "terminal signal payload");
					/* Explicit supervisor signals target the session leader's
					 * group; keyboard control characters still go through N_TTY.
					 */
					REQUIRE(!kill(-child, frame[4]) || errno == ESRCH, "terminal process-group signal");
				}
				have = 0;
			}
		}
		REQUIRE(!(fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)), "terminal control disconnected");
	}
	close(pidfd);
	return status;
}
