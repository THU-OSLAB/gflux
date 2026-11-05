/* SPDX-License-Identifier: GPL-2.0 */
/* Minimal OCI init, built with the fixed Flux glibc. No host syscalls/backend. */
#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <linux/openat2.h>
#include <linux/mount.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include "gflux/mpk.h"
#include "gflux/exec_image.h"
#include "guest_caps.h"

#define CONTROL "/gflux-control"
#define ROOT "/gflux-root"
#define RUNTIME "/backends/linux"
#define LAUNCH_MAGIC "GFLXOCI6"
#define MASK_FILE "/gflux-mask-file"
#define CONFIG_LIMIT (1024U * 1024U)
#define STRING_LIMIT 4096U
#define VECTOR_LIMIT 1024U
#define MOUNT_LIMIT 64U
#define FLAG_ROOT_RO 1U
#define FLAG_TERMINAL 2U
#define FLAG_NO_NEW_PRIVS 4U
#define FLAG_IMMUTABLE_EXEC 8U

/* The benchmark-only MPK-off image expects key 0; production images keep
 * the restricted application domain check at the earliest libc entry.
 */
#ifndef GFLUX_EXPECTED_APP_PKRU
#define GFLUX_EXPECTED_APP_PKRU GFLUX_MPK_APP_PKRU
#endif

volatile unsigned int gflux_libc_entry_pkru;
static unsigned char *cursor, *limit;
static int control_ready, child_process;
static int exec_error_fd = -1;
static int diagnostic_fd = STDERR_FILENO;

struct guest_mount {
	uint64_t flags;
	char *target, *source, *type, *data;
};

struct launch {
	uint32_t flags, namespaces, uid, gid, mask, width, height;
	uint32_t argc, envc, ngids, nmounts, nlimits;
	uint32_t nmasked, nreadonly;
	char *cwd, *hostname, **argv, **env;
	char **masked, **readonly;
	gid_t *gids;
	struct guest_mount *mounts;
	struct gflux_cap_policy caps;
	struct guest_limit {
		uint32_t resource;
		struct rlimit value;
	} *limits;
};

static int publish(const char *name, const char *contents)
{
	char staging[PATH_MAX], target[PATH_MAX];
	int fd, saved;
	size_t size = strlen(contents);

	if (snprintf(staging, sizeof(staging), CONTROL "/%s.tmp", name) >= (int)sizeof(staging) ||
	    snprintf(target, sizeof(target), CONTROL "/%s", name) >= (int)sizeof(target))
		return -1;
	fd = open(staging, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	if (write(fd, contents, size) != (ssize_t)size || fsync(fd)) {
		saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	if (close(fd) || rename(staging, target))
		return -1;
	return 0;
}

static void failed(const char *operation)
{
	int saved = errno;

	dprintf(diagnostic_fd, "[gflux-oci] failed: %s errno=%d (%s)\n", operation, saved, strerror(saved));
	if (child_process) {
		if (exec_error_fd >= 0) {
			ssize_t ignored = write(exec_error_fd, "E", 1);
			(void)ignored;
		}
		_exit(126);
	}
	if (control_ready) {
		publish("failed", "bootstrap failure\n");
		publish("result", "exit 126\n");
	}
	/* PID 1 must not panic the kernel on a configuration failure. env owns
	 * bounded bootstrap timeout and final VM/backend teardown.
	 */
	for (;;)
		pause();
}
#define REQUIRE(test, operation) do { if (!(test)) failed(operation); } while (0)

#include "virtio_ports.h"
#include "stdio_transport.h"
#include "terminal_transport.h"

static uint32_t word(void)
{
	uint32_t value;

	REQUIRE((size_t)(limit - cursor) >= sizeof(value), "truncated launch word");
	memcpy(&value, cursor, sizeof(value));
	cursor += sizeof(value);
	return value;
}

static char *string(void)
{
	uint32_t size = word();
	char *value = (char *)cursor;

	REQUIRE(size && size <= STRING_LIMIT && size <= (size_t)(limit - cursor), "launch string size");
	REQUIRE(!cursor[size - 1] && !memchr(cursor, 0, size - 1), "launch string termination");
	cursor += size;
	return value;
}

static uint64_t wide(void)
{
	uint64_t low = word(), high = word();
	return low | high << 32;
}

static struct launch load_config(void)
{
	struct launch cfg = {};
	struct stat st;
	unsigned char *bytes;
	uint32_t i;
	size_t received = 0;
	int fd = open(CONTROL "/launch.bin", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);

	REQUIRE(fd >= 0 && !fstat(fd, &st), "open launch description");
	REQUIRE(S_ISREG(st.st_mode) && st.st_size >= 8 && st.st_size <= CONFIG_LIMIT, "launch size");
	bytes = malloc(st.st_size);
	REQUIRE(bytes, "allocate launch description");
	while (received < (size_t)st.st_size) {
		ssize_t got = read(fd, bytes + received, st.st_size - received);
		REQUIRE(got > 0, "read launch description");
		received += got;
	}
	REQUIRE(!close(fd) && !memcmp(bytes, LAUNCH_MAGIC, 8), "launch protocol version");
	cursor = bytes + 8;
	limit = bytes + received;
	cfg.flags = word(); cfg.namespaces = word(); cfg.uid = word(); cfg.gid = word();
	cfg.mask = word(); cfg.width = word(); cfg.height = word();
	cfg.argc = word(); cfg.envc = word(); cfg.ngids = word(); cfg.nmounts = word();
	cfg.nlimits = word();
	REQUIRE(cfg.argc && cfg.argc <= VECTOR_LIMIT && cfg.envc <= VECTOR_LIMIT &&
		cfg.ngids <= VECTOR_LIMIT && cfg.nmounts <= MOUNT_LIMIT && cfg.nlimits <= RLIM_NLIMITS && cfg.mask <= 0777 &&
		!(cfg.flags & ~(FLAG_ROOT_RO | FLAG_TERMINAL | FLAG_NO_NEW_PRIVS | FLAG_IMMUTABLE_EXEC)), "launch bounds");
	REQUIRE(!(cfg.flags & FLAG_IMMUTABLE_EXEC) || (cfg.flags & FLAG_ROOT_RO),
		"immutable execution requires read-only root");
	cfg.cwd = string(); cfg.hostname = string();
	cfg.argv = calloc(cfg.argc + 1, sizeof(char *));
	cfg.env = calloc(cfg.envc + 1, sizeof(char *));
	cfg.gids = calloc(cfg.ngids ?: 1, sizeof(gid_t));
	cfg.mounts = calloc(cfg.nmounts ?: 1, sizeof(*cfg.mounts));
	cfg.limits = calloc(cfg.nlimits ?: 1, sizeof(*cfg.limits));
	REQUIRE(cfg.argv && cfg.env && cfg.gids && cfg.mounts && cfg.limits, "allocate launch vectors");
	for (i = 0; i < cfg.argc; i++) cfg.argv[i] = string();
	for (i = 0; i < cfg.envc; i++) cfg.env[i] = string();
	for (i = 0; i < cfg.ngids; i++) cfg.gids[i] = word();
	for (i = 0; i < cfg.nmounts; i++) {
		cfg.mounts[i].flags = wide();
		cfg.mounts[i].target = string(); cfg.mounts[i].source = string();
		cfg.mounts[i].type = string(); cfg.mounts[i].data = string();
	}
	for (i = 0; i < cfg.nlimits; i++) {
		uint32_t previous;
		cfg.limits[i].resource = word();
		cfg.limits[i].value.rlim_cur = wide();
		cfg.limits[i].value.rlim_max = wide();
		REQUIRE(sizeof(rlim_t) == sizeof(uint64_t) && cfg.limits[i].resource < RLIM_NLIMITS &&
			cfg.limits[i].value.rlim_cur <= cfg.limits[i].value.rlim_max, "resource limit bounds");
		for (previous = 0; previous < i; previous++)
			REQUIRE(cfg.limits[previous].resource != cfg.limits[i].resource, "duplicate resource limit");
	}
	cfg.caps.present = word();
	for (i = 0; i < GFLUX_CAP_SET_COUNT; i++) cfg.caps.mask[i] = wide();
	REQUIRE(caps_valid(&cfg.caps), "capability policy bounds");
	cfg.nmasked = word(); cfg.nreadonly = word();
	REQUIRE(cfg.nmasked <= VECTOR_LIMIT && cfg.nreadonly <= VECTOR_LIMIT, "path policy counts");
	cfg.masked = calloc(cfg.nmasked ?: 1, sizeof(char *));
	cfg.readonly = calloc(cfg.nreadonly ?: 1, sizeof(char *));
	REQUIRE(cfg.masked && cfg.readonly, "path policy vectors");
	for (i = 0; i < cfg.nmasked; i++) cfg.masked[i] = string();
	for (i = 0; i < cfg.nreadonly; i++) cfg.readonly[i] = string();
	REQUIRE(cursor == limit, "trailing launch bytes");
	return cfg;
}

static int in_root(int root, const char *path, int flags)
{
	struct open_how how = {
		.flags = flags | O_CLOEXEC,
		.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS,
	};
	return syscall(SYS_openat2, root, path, &how, sizeof(how));
}

static void mkdir_tree(int root, const char *path)
{
	char copy[PATH_MAX];
	char *position;
	int parent;

	REQUIRE(path[0] == '/' && strlen(path) < sizeof(copy), "mount target path");
	strcpy(copy, path);
	for (position = copy + 1;; position++) {
		char last = *position;
		char *slash;

		if (last && last != '/') continue;
		*position = 0;
		parent = in_root(root, copy, O_PATH | O_DIRECTORY);
		if (parent >= 0) {
			close(parent);
			*position = last;
			if (!last) break;
			continue;
		}
		REQUIRE(errno == ENOENT, "mount target existing directory");
		slash = strrchr(copy, '/');
		if (slash[1]) {
			*slash = 0;
			parent = in_root(root, copy[0] ? copy : "/", O_PATH | O_DIRECTORY);
			REQUIRE(parent >= 0, "mount target parent");
			REQUIRE(!mkdirat(parent, slash + 1, 0755) || errno == EEXIST, "mount target mkdir");
			close(parent);
			*slash = '/';
		}
		*position = last;
		if (!last) break;
	}
}

static void fd_path(int fd, char *buffer, size_t size)
{
	REQUIRE(snprintf(buffer, size, "/proc/self/fd/%d", fd) < (int)size, "mount fd path");
}

static void mount_at(int root, const struct guest_mount *entry)
{
	char target[64];
	int fd;

	mkdir_tree(root, entry->target);
	fd = in_root(root, entry->target, O_PATH | O_DIRECTORY);
	REQUIRE(fd >= 0, "mount target resolution");
	fd_path(fd, target, sizeof(target));
	REQUIRE(!mount(entry->source, target, entry->type, entry->flags,
		entry->data[0] ? entry->data : NULL), entry->target);
	close(fd);
}

static int bind_runtime_file(int root, const char *source, const char *target)
{
	char fdname[64];
	struct stat st;
	int fd = in_root(root, target, O_PATH);

	if (fd < 0 && errno == ENOENT)
		return 0;
	REQUIRE(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode), "runtime target resolution");
	fd_path(fd, fdname, sizeof(fdname));
	REQUIRE(!mount(source, fdname, NULL, MS_BIND, NULL), "bind Flux runtime file");
	/* Reopen after mounting: the old fd refers to the covered inode. */
	close(fd);
	fd = in_root(root, target, O_PATH);
	REQUIRE(fd >= 0, "runtime rebound target");
	fd_path(fd, fdname, sizeof(fdname));
	REQUIRE(!mount(NULL, fdname, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL),
		"protect Flux runtime file");
	close(fd);
	return 1;
}

static void path_policy(const char *path, int masked)
{
	struct mount_attr attr = { .attr_set = MOUNT_ATTR_RDONLY };
	struct stat st;
	char target[64];
	int root = open(ROOT, O_PATH | O_DIRECTORY | O_CLOEXEC);
	int fd;

	/* A prior policy may have overmounted '/'. Always resolve against the
	 * current visible root, never a descriptor into a covered old tree.
	 */
	REQUIRE(root >= 0, "path policy current root");
	fd = in_root(root, path, O_PATH);
	close(root);

	/* As in Flux, absent optional paths are harmless; a resolution failure
	 * (including proc magic links) is not silently treated as absence.
	 */
	if (fd < 0 && errno == ENOENT) return;
	REQUIRE(fd >= 0 && !fstat(fd, &st), "path policy target resolution");
	fd_path(fd, target, sizeof(target));
	if (masked && S_ISDIR(st.st_mode)) {
		REQUIRE(!mount("tmpfs", target, "tmpfs", MS_RDONLY | MS_NODEV | MS_NOSUID | MS_NOEXEC,
			"mode=000,size=4k"), "mask directory");
	} else {
		int source, tree;
		/* A private empty regular file has /dev/null's read-EOF behavior,
		 * without relying on a caller-controlled /dev/null device or symlink.
		 */
		source = masked ? open(MASK_FILE, O_PATH | O_CLOEXEC) : fd;
		REQUIRE(source >= 0, "path policy source");
		tree = syscall(SYS_open_tree, source, "", AT_EMPTY_PATH | OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC |
			(!masked && S_ISDIR(st.st_mode) ? AT_RECURSIVE : 0));
		if (masked) close(source);
		REQUIRE(tree >= 0, "clone path policy mount");
		if (masked) attr.attr_set |= MOUNT_ATTR_NODEV | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NOEXEC;
		/* Set only RDONLY; preserve existing restrictions on this mount and
		 * every nested mount instead of silently leaving writable children.
		 */
		REQUIRE(!syscall(SYS_mount_setattr, tree, "", AT_EMPTY_PATH | AT_RECURSIVE,
			&attr, sizeof(attr)), "readonly path attributes");
		REQUIRE(!syscall(SYS_move_mount, tree, "", fd, "",
			MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_EMPTY_PATH), "attach path policy mount");
		close(tree);
	}
	close(fd);
}

static void apply_path_policies(const struct launch *cfg)
{
	unsigned int i;
	if (cfg->nmasked) {
		int fd = open(MASK_FILE, O_RDONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
		REQUIRE(fd >= 0 && !close(fd), "private mask source");
	}
	for (i = 0; i < cfg->nmasked; i++) path_policy(cfg->masked[i], 1);
	for (i = 0; i < cfg->nreadonly; i++) path_policy(cfg->readonly[i], 0);
}

static void install_runtime(int root)
{
	static const char *const directories[] = {
		"/lib/x86_64-linux-gnu", "/usr/lib/x86_64-linux-gnu", "/lib64", "/usr/lib64", "/lib", "/usr/lib"
	};
	DIR *directory = opendir(RUNTIME);
	struct dirent *entry;
	unsigned int i;
	int libc_installed = 0, loader_installed = 0;

	REQUIRE(directory, "Flux runtime directory");
	while ((entry = readdir(directory))) {
		char source[PATH_MAX], target[PATH_MAX];

		if (!strstr(entry->d_name, ".so.")) continue;
		REQUIRE(snprintf(source, sizeof(source), RUNTIME "/%s", entry->d_name) < (int)sizeof(source), "runtime source");
		for (i = 0; i < sizeof(directories) / sizeof(directories[0]); i++) {
			int installed;
			REQUIRE(snprintf(target, sizeof(target), "%s/%s", directories[i], entry->d_name) < (int)sizeof(target), "runtime target");
			installed = bind_runtime_file(root, source, target);
			if (!strcmp(entry->d_name, "libc.so.6")) libc_installed += installed;
			if (!strcmp(entry->d_name, "ld-linux-x86-64.so.2")) loader_installed += installed;
		}
	}
	REQUIRE(!closedir(directory) && libc_installed && loader_installed, "bundle GNU libc/loader targets");
	dprintf(diagnostic_fd, "[gflux-oci] Flux runtime installed in guest mount view\n");
}

static void setup_dev(int root)
{
	static const struct { const char *name; unsigned int major, minor; } nodes[] = {
		{ "null", 1, 3 }, { "zero", 1, 5 }, { "full", 1, 7 },
		{ "random", 1, 8 }, { "urandom", 1, 9 }, { "tty", 5, 0 },
	};
	int directory = in_root(root, "/dev", O_PATH | O_DIRECTORY);
	unsigned int i;

	REQUIRE(directory >= 0, "guest dev directory");
	for (i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++)
	{
		REQUIRE(!mknodat(directory, nodes[i].name, S_IFCHR | 0666,
			makedev(nodes[i].major, nodes[i].minor)) || errno == EEXIST, "guest device node");
		REQUIRE(!fchmodat(directory, nodes[i].name, 0666, 0), "guest device permissions");
	}
	REQUIRE(!symlinkat("/proc/self/fd", directory, "fd") || errno == EEXIST, "guest dev fd link");
	REQUIRE(!symlinkat("pts/ptmx", directory, "ptmx") || errno == EEXIST, "guest ptmx link");
	close(directory);
}

static void setup_filesystem(struct launch *cfg)
{
	int root;
	unsigned int i;

	/* Mount proc after entering the child's PID namespace, not in PID 1's
	 * outer namespace before fork. Mount order remains exactly the OCI order.
	 */
	REQUIRE(!mkdir("/proc", 0555) || errno == EEXIST, "bootstrap proc mountpoint");
	REQUIRE(!mount("proc", "/proc", "proc", MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL), "bootstrap proc mount");
	REQUIRE(!mkdir(ROOT, 0700) || errno == EEXIST, "root mountpoint");
	REQUIRE(!mount("gflux-root", ROOT, "virtiofs", MS_NODEV | MS_NOSUID |
		((cfg->flags & FLAG_ROOT_RO) ? MS_RDONLY : 0), NULL), "bundle root mount");
	root = open(ROOT, O_PATH | O_DIRECTORY | O_CLOEXEC);
	REQUIRE(root >= 0, "bundle root handle");
	for (i = 0; i < cfg->nmounts; i++) {
		mount_at(root, &cfg->mounts[i]);
		if (!strcmp(cfg->mounts[i].target, "/dev") && !strcmp(cfg->mounts[i].type, "tmpfs"))
			setup_dev(root);
	}
	if (cfg->flags & FLAG_IMMUTABLE_EXEC) {
		/* Env asserts an immutable host export and enforces read-only access.
		 * This root already contains the selected loader/libc (the experiment
		 * installs the matching patched Flux runtime before publication).
		 */
		REQUIRE(!syscall(SYS_arch_prctl, ARCH_GFLUX_IMMUTABLE_EXEC, root),
			"register immutable executable root");
	} else {
		install_runtime(root);
	}
	apply_path_policies(cfg);
	close(root);
}

static void child_exec(struct launch *cfg, int pipes[3][2], int handshake)
{
	unsigned int i;
	struct winsize size = { .ws_col = cfg->width, .ws_row = cfg->height };

	child_process = 1;
	if (cfg->flags & FLAG_TERMINAL) {
		REQUIRE(dup2(terminal_fd, 0) == 0 && dup2(terminal_fd, 1) == 1 && dup2(terminal_fd, 2) == 2,
			"application terminal stdio");
	} else {
		/* Only the executed application owns these streams. Bootstrap
		 * diagnostics retain a separate CLOEXEC descriptor to the UART. */
		REQUIRE(dup2(pipes[0][0], 0) == 0 && dup2(pipes[1][1], 1) == 1 && dup2(pipes[2][1], 2) == 2,
			"application pipe stdio");
	}
	/* The supervisor must retain its bootstrap/control mounts. Give the
	 * payload its own mount namespace before installing and moving its root.
	 */
	REQUIRE(!unshare(CLONE_NEWNS), "application mount namespace");
	setup_filesystem(cfg);
	REQUIRE(setsid() >= 0, "application session");
	if (cfg->flags & FLAG_TERMINAL) {
		REQUIRE(!ioctl(0, TIOCSCTTY, 1), "application controlling terminal");
		REQUIRE(!ioctl(0, TIOCSWINSZ, &size), "application console size");
	}
	/* The bootstrap root is initramfs, which cannot be pivot_root()'d.
	 * Move the prepared root onto the namespace root before chroot, as in
	 * switch_root. A plain chroot leaves current_chrooted() true and Linux
	 * correctly rejects later CLONE_NEWUSER. Do not weaken that kernel check.
	 */
	REQUIRE(!chdir(ROOT), "application root cwd");
	REQUIRE(!mount(".", "/", NULL, MS_MOVE, NULL), "application namespace root");
	REQUIRE(!chroot(".") && !chdir(cfg->cwd), "application root/cwd");
	REQUIRE(!caps_prepare(&cfg->caps, cfg->uid), "prepare application capabilities");
	REQUIRE(!setgroups(cfg->ngids, cfg->gids), "application supplementary groups");
	REQUIRE(!setgid(cfg->gid), "application group");
	REQUIRE(!setuid(cfg->uid), "application user");
	REQUIRE(!caps_apply(&cfg->caps, cfg->uid), "apply application capabilities");
	umask(cfg->mask);
	/* Match Flux: set identity before resource limits. In particular, a new
	 * NPROC ceiling must not mark setuid as an over-limit identity change and
	 * reject the initial exec. Parent init retains its own supervision limits.
	 */
	for (i = 0; i < cfg->nlimits; i++) {
		struct rlimit actual;
		if (setrlimit(cfg->limits[i].resource, &cfg->limits[i].value)) {
			int saved = errno;
			dprintf(diagnostic_fd, "[gflux-oci] rlimit resource=%u soft=%llu hard=%llu rejected\n",
				cfg->limits[i].resource, (unsigned long long)cfg->limits[i].value.rlim_cur,
				(unsigned long long)cfg->limits[i].value.rlim_max);
			errno = saved;
			failed("application resource limit");
		}
		REQUIRE(!getrlimit(cfg->limits[i].resource, &actual) &&
			actual.rlim_cur == cfg->limits[i].value.rlim_cur &&
			actual.rlim_max == cfg->limits[i].value.rlim_max, "resource limit verification");
	}
	if (cfg->flags & FLAG_NO_NEW_PRIVS)
		REQUIRE(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), "no_new_privileges");
	REQUIRE(diagnostic_fd >= 3 && diagnostic_fd < handshake, "bootstrap descriptor order");
	if (diagnostic_fd > 3)
		REQUIRE(!syscall(SYS_close_range, 3U, (unsigned int)diagnostic_fd - 1, 0U), "close inherited descriptors");
	if (diagnostic_fd + 1 < handshake)
		REQUIRE(!syscall(SYS_close_range, (unsigned int)diagnostic_fd + 1, (unsigned int)handshake - 1, 0U), "close inherited descriptors");
	REQUIRE(!syscall(SYS_close_range, (unsigned int)handshake + 1, UINT_MAX, 0U), "close inherited descriptors");
	environ = cfg->env;
	execvp(cfg->argv[0], cfg->argv);
	failed("application exec");
}


int main(void)
{
	struct launch cfg;
	int status, pipes[3][2] = {}, handshake[2];
	unsigned int i;
	pid_t child;
	char result[32], byte;

	setbuf(stdout, NULL); setbuf(stderr, NULL);
	REQUIRE(getpid() == 1 && gflux_libc_entry_pkru == GFLUX_EXPECTED_APP_PKRU, "native MPK init domain");
	diagnostic_fd = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
	REQUIRE(diagnostic_fd >= 3, "bootstrap diagnostic descriptor");
	REQUIRE(!mkdir(CONTROL, 0700) || errno == EEXIST, "control mountpoint");
	REQUIRE(!mount("gflux-control", CONTROL, "virtiofs", MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL), "control mount");
	control_ready = 1;
	cfg = load_config();
	/* The launch description already names every requested namespace. A
	 * container without a PID namespace must retain the guest's initial PID
	 * namespace (for example, reboot CAD_ON/CAD_OFF is defined only there).
	 */
	REQUIRE(!unshare(cfg.namespaces), "guest namespaces");
	REQUIRE(!mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), "private mount propagation");
	if (cfg.hostname[0]) REQUIRE(!sethostname(cfg.hostname, strlen(cfg.hostname)), "guest hostname");
	REQUIRE(!pipe2(handshake, O_CLOEXEC), "exec handshake");
	if (!(cfg.flags & FLAG_TERMINAL)) {
		open_stream_ports();
		for (i = 0; i < 3; i++) REQUIRE(!pipe2(pipes[i], O_CLOEXEC), "stdio pipes");
	} else {
		open_terminal_port();
	}
	child = fork();
	REQUIRE(child >= 0, "application fork");
	if (!child) { close(handshake[0]); exec_error_fd = handshake[1]; child_exec(&cfg, pipes, handshake[1]); }
	close(handshake[1]);
	if (!(cfg.flags & FLAG_TERMINAL)) {
		close(pipes[0][0]); close(pipes[1][1]); close(pipes[2][1]);
	}
	/* Successful exec closes the CLOEXEC pipe; checked setup failures send
	 * an error byte. The application wait status remains authoritative.
	 */
	REQUIRE(read(handshake[0], &byte, 1) == 0 && !close(handshake[0]), "exec handshake completion");
	REQUIRE(!publish("started", "started\n"), "publish application start");
	if (cfg.flags & FLAG_TERMINAL) {
		status = terminal_wait(child);
	} else {
		status = stream_relay(child, pipes);
	}
	status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
	sync();
	REQUIRE(snprintf(result, sizeof(result), "exit %d\n", status) < (int)sizeof(result), "exit status format");
	REQUIRE(!publish("result", result), "publish application result");
	printf("[gflux-oci] application exit=%d\n", status);
	for (;;) pause();
}
