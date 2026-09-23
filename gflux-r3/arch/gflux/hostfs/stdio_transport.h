/* SPDX-License-Identifier: GPL-2.0 */
/* Private bootstrap/ env stream protocol over three ordinary virtio ports.
 * LE32 payload size (<=4096), zero means EOF. Receivers acknowledge output
 * EOF only after forwarding all preceding bytes. No application FD is a TTY.
 */
#define STDIO_CHUNK 4096
#define STDIO_HELLO 0xa6
#define STDIO_ACK 0xa5
#define STDIO_CLOSED 0xe1

static int stream_ports[3] = { -1, -1, -1 };

static void open_stream_ports(void)
{
	static const char *const names[] = { "gflux.stdin", "gflux.stdout", "gflux.stderr" };
	open_virtio_ports(names, stream_ports, 3, STDIO_HELLO);
}

struct stream_output {
	unsigned char bytes[4 + STDIO_CHUNK];
	size_t count, sent;
	int eof, acknowledged;
};

static int stream_relay(pid_t child, int pipes[3][2])
{
	struct stream_output out[2] = {};
	unsigned char header[4], input[STDIO_CHUNK];
	size_t header_have = 0, input_size = 0, input_have = 0, input_sent = 0;
	int input_eof = 0, input_closed = 0, notify_closed = 0, done = 0, status = 0;
	int pidfd = syscall(SYS_pidfd_open, child, 0);
	struct pollfd fds[7];

	REQUIRE(pidfd >= 0, "stdio child pidfd");
	for (unsigned int i = 0; i < 3; i++) {
		int fd = i ? pipes[i][0] : pipes[0][1];
		REQUIRE(fcntl(fd, F_SETFL, O_NONBLOCK) >= 0, "stdio pipe nonblock");
	}
	while (!done || !out[0].acknowledged || !out[1].acknowledged || notify_closed) {
		fds[0] = (struct pollfd) { .fd = stream_ports[0], .events =
			(!input_closed && !input_eof && (!input_size || input_have < input_size) ? POLLIN : 0) |
			(notify_closed ? POLLOUT : 0) };
		fds[1] = (struct pollfd) { .fd = input_closed ? -1 : pipes[0][1],
			.events = input_size && input_have == input_size ? POLLOUT : 0 };
		for (unsigned int i = 0; i < 2; i++) {
			fds[2 + i] = (struct pollfd) { .fd = out[i].eof || out[i].count != out[i].sent ? -1 : pipes[i + 1][0],
				.events = out[i].count == out[i].sent ? POLLIN : 0 };
			fds[4 + i] = (struct pollfd) { .fd = out[i].acknowledged && done ? -1 : stream_ports[i + 1],
				.events = POLLIN | (!out[i].acknowledged && out[i].sent < out[i].count ? POLLOUT : 0) };
		}
		fds[6] = (struct pollfd) { .fd = done ? -1 : pidfd, .events = POLLIN };
		if (poll(fds, 7, -1) < 0) { REQUIRE(errno == EINTR, "stdio relay poll"); continue; }
		if (fds[0].revents & POLLIN) {
			ssize_t got;
			if (header_have < 4) {
				got = read(stream_ports[0], header + header_have, 4 - header_have);
				if (got > 0) header_have += got;
				else REQUIRE(got < 0 && (errno == EAGAIN || errno == EINTR), "stdio input header");
				if (header_have == 4) {
					input_size = (uint32_t)header[0] | (uint32_t)header[1] << 8 |
						(uint32_t)header[2] << 16 | (uint32_t)header[3] << 24;
					REQUIRE(input_size <= STDIO_CHUNK, "stdio input length");
					if (!input_size) { input_eof = input_closed = 1; close(pipes[0][1]); }
				}
			} else if (input_have < input_size) {
				got = read(stream_ports[0], input + input_have, input_size - input_have);
				if (got > 0) input_have += got;
				else REQUIRE(got < 0 && (errno == EAGAIN || errno == EINTR), "stdio input data");
			}
		}
		if (fds[1].revents & POLLOUT) {
			ssize_t sent = write(pipes[0][1], input + input_sent, input_size - input_sent);
			if (sent > 0) {
				input_sent += sent;
				if (input_sent == input_size) header_have = input_size = input_have = input_sent = 0;
			} else REQUIRE(sent < 0 && (errno == EAGAIN || errno == EINTR || errno == EPIPE), "stdio input pipe");
		}
		if (!input_closed && (fds[1].revents & (POLLHUP | POLLERR))) {
			close(pipes[0][1]); input_closed = notify_closed = 1;
		}
		if (notify_closed && (fds[0].revents & POLLOUT)) {
			unsigned char closed = STDIO_CLOSED;
			ssize_t sent = write(stream_ports[0], &closed, 1);
			if (sent == 1) notify_closed = 0;
			else REQUIRE(sent < 0 && (errno == EAGAIN || errno == EINTR), "stdio input close notice");
		}
		REQUIRE(!(fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)), "stdio input disconnected");
		for (unsigned int i = 0; i < 2; i++) {
			if (fds[4 + i].revents & POLLIN) {
				unsigned char reply;
				ssize_t got = read(stream_ports[i + 1], &reply, 1);
				if (got == 1) {
					if (reply > 0 && reply <= 64) {
						REQUIRE(done || !kill(-child, reply) || errno == ESRCH, "stdio process-group signal");
						continue;
					}
					REQUIRE(reply == STDIO_CLOSED || (reply == STDIO_ACK && out[i].eof && out[i].sent == out[i].count), "stdio output acknowledgement");
					if (!out[i].eof) close(pipes[i + 1][0]);
					out[i].eof = out[i].acknowledged = 1;
				} else REQUIRE(got < 0 && (errno == EAGAIN || errno == EINTR), "stdio output reply");
			}
			if (out[i].acknowledged) continue;
			if (fds[2 + i].revents & (POLLIN | POLLHUP)) {
				ssize_t got = read(pipes[i + 1][0], out[i].bytes + 4, STDIO_CHUNK);
				if (got >= 0) {
					for (unsigned int j = 0; j < 4; j++) out[i].bytes[j] = (uint32_t)got >> (8 * j);
					out[i].count = 4 + got; out[i].sent = 0;
					if (!got) { out[i].eof = 1; close(pipes[i + 1][0]); }
				} else REQUIRE(errno == EAGAIN || errno == EINTR, "stdio output pipe");
			}
			if (fds[4 + i].revents & POLLOUT) {
				ssize_t sent = write(stream_ports[i + 1], out[i].bytes + out[i].sent, out[i].count - out[i].sent);
				if (sent > 0) out[i].sent += sent;
				else REQUIRE(sent < 0 && (errno == EAGAIN || errno == EINTR), "stdio output transport");
			}
			REQUIRE(!(fds[4 + i].revents & (POLLHUP | POLLERR | POLLNVAL)), "stdio output disconnected");
		}
		if (!done && (fds[6].revents & POLLIN)) {
			REQUIRE(waitpid(child, &status, 0) == child, "stdio child wait");
			done = 1;
			if (!input_closed) { close(pipes[0][1]); input_closed = notify_closed = 1; }
		}
	}
	close(pidfd);
	for (unsigned int i = 0; i < 3; i++) close(stream_ports[i]);
	return status;
}
