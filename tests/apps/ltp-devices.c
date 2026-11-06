// SPDX-License-Identifier: GPL-2.0
/* LibOS-only LTP environment preparation; never configure host loop devices. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <linux/magic.h>
#include <linux/major.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "../../kernel/arch/gflux/include/uapi/gflux/path_stats.h"
#include "../../kernel/arch/gflux/include/uapi/gflux/runtime.h"

/* Linux's registered misc-device ABI; not a host pathname or host FD. */
#define LOOP_CONTROL_MINOR 237
#define FUSE_DEVICE_MINOR 229
#define BTRFS_CONTROL_MINOR 234
#define CHECK(test) do { if (!(test)) { \
	fprintf(stderr, "ltp-devices:%d: %s errno=%d\n", __LINE__, #test, errno); \
	exit(125); } } while (0)

static void node(int directory, const char *name, mode_t type, dev_t device)
{
	struct stat st;

	CHECK(!mknodat(directory, name, type | 0600, device) || errno == EEXIST);
	CHECK(!fstatat(directory, name, &st, AT_SYMLINK_NOFOLLOW));
	CHECK((st.st_mode & S_IFMT) == type && st.st_rdev == device);
}

static int optional_sysfs_node(int directory, const char *path, const char *name)
{
	char value[32];
	unsigned int major, minor;
	ssize_t length;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0) {
		CHECK(errno == ENOENT);
		return 0;
	}
	length = read(fd, value, sizeof(value) - 1);
	CHECK(!close(fd) && length > 0);
	value[length] = '\0';
	CHECK(sscanf(value, "%u:%u", &major, &minor) == 2);
	node(directory, name, S_IFCHR, makedev(major, minor));
	return 1;
}

static void watch_loop_partitions(int number, int last_partition)
{
	char sysfs[80], name[32], value[32];
	unsigned int major, minor;
	int fd, created[3] = { 0 };

	for (int attempt = 0; attempt < 300; attempt++) {
		for (int part = 1; part <= last_partition; part++) {
			if (created[part])
				continue;
			if (snprintf(sysfs, sizeof(sysfs), "/sys/block/loop%d/loop%dp%d/dev",
				     number, number, part) >= (int)sizeof(sysfs) ||
			    snprintf(name, sizeof(name), "/dev/loop%dp%d", number, part) >= (int)sizeof(name))
				_exit(2);
			fd = open(sysfs, O_RDONLY | O_CLOEXEC);
			if (fd < 0)
				continue;
			ssize_t length = read(fd, value, sizeof(value) - 1);

			close(fd);
			if (length > 0) {
				value[length] = '\0';
				if (sscanf(value, "%u:%u", &major, &minor) == 2 &&
				    (!mknod(name, S_IFBLK | 0600, makedev(major, minor)) ||
				     errno == EEXIST))
					created[part] = 1;
			}
		}
		if (created[last_partition])
			_exit(0);
		usleep(100000);
	}
	_exit(2);
}

int main(int argc, char **argv)
{
	struct gflux_path_snapshot snapshot = { };
	struct loop_info64 info;
	struct statfs filesystem;
	char name[32];
	int stats, directory, net_directory, control, number, loop;
	int ramdisk = 0, userfaultfd, tun;

	CHECK(argc >= 2 && argv[1][0] == '/');
	/* Fail before mknod if accidentally invoked outside our native test VM.
	 * A regular file with the same name cannot implement the snapshot ioctl.
	 */
	stats = open("/proc/gflux_path_stats", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (stats >= 0) {
		CHECK(!ioctl(stats, GFLUX_PATH_STATS_SNAPSHOT, &snapshot));
		CHECK(snapshot.version == GFLUX_PATH_STATS_VERSION && snapshot.tsc_hz);
		CHECK(!close(stats));
	} else {
#ifdef __x86_64__
		typedef long (*linux_gate_t)(long, ...);
		linux_gate_t gate;
#endif

		CHECK(errno == ENOENT);
#ifdef __x86_64__
		/* Native Linux has no monitor statistics. Its fixed CALL gate
		 * must execute the same LibOS getpid as libc. An ordinary host
		 * has no such gate and faults here, before any device is created.
		 */
		gate = *(linux_gate_t *)GFLUX_RUNTIME_HEADER_ADDR;
		CHECK(gate && gate(SYS_getpid, 0L, 0L, 0L, 0L, 0L, 0L) == getpid());
#else
		CHECK(0);
#endif
	}
	directory = open("/dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	CHECK(directory >= 0 && !fstatfs(directory, &filesystem));
	CHECK(filesystem.f_type == TMPFS_MAGIC && geteuid() == 0);
	/* LTP's ordinary NTFS fallback uses a guest ntfs-3g process. This is
	 * unrelated to the host virtiofsd backend, which remains virtio-fs.
	 */
	node(directory, "fuse", S_IFCHR, makedev(MISC_MAJOR, FUSE_DEVICE_MINOR));
	node(directory, "btrfs-control", S_IFCHR, makedev(MISC_MAJOR, BTRFS_CONTROL_MINOR));
	node(directory, "loop-control", S_IFCHR, makedev(MISC_MAJOR, LOOP_CONTROL_MINOR));
	/* The OCI /dev tmpfs hides initramfs nodes. LTP's soft-offline cleanup
	 * reads the guest kernel log through the standard char-device ABI.
	 */
	node(directory, "kmsg", S_IFCHR, makedev(MEM_MAJOR, 11));
	userfaultfd = optional_sysfs_node(directory,
					 "/sys/class/misc/userfaultfd/dev", "userfaultfd");
	/* OCI's /dev tmpfs also masks the TUN device. Read the guest kernel's
	 * registered misc-device number before creating the netns test node.
	 */
	CHECK(!mkdirat(directory, "net", 0755) || errno == EEXIST);
	net_directory = openat(directory, "net", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	CHECK(net_directory >= 0);
	tun = optional_sysfs_node(net_directory, "/sys/class/misc/tun/dev", "tun");
	CHECK(!close(net_directory));
	if (!access("/sys/block/ram0", F_OK)) {
		node(directory, "ram0", S_IFBLK, makedev(RAMDISK_MAJOR, 0));
		ramdisk = 1;
	}
	control = openat(directory, "loop-control", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	CHECK(control >= 0);
	number = ioctl(control, LOOP_CTL_GET_FREE);
	CHECK(number >= 0 && number < 256);
	CHECK(!close(control));
	/* The native test image uses loop's default max_part=0 (no minor shift).
	 * Fresh VMs run one LTP case at a time, so the selected free loop stays
	 * available until LTP attaches its own per-case backing file.
	 */
	CHECK(snprintf(name, sizeof(name), "loop%d", number) < (int)sizeof(name));
	node(directory, name, S_IFBLK, makedev(LOOP_MAJOR, number));
	loop = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	CHECK(loop >= 0);
	CHECK(ioctl(loop, LOOP_GET_STATUS64, &info) == -1 && errno == ENXIO);
	CHECK(!close(loop) && !close(directory));
	if (argc == 4 && (!strcmp(argv[3], "ioctl_loop01") ||
			  !strcmp(argv[3], "ioctl09"))) {
		pid_t watcher = fork();

		CHECK(watcher >= 0);
		if (!watcher) {
			close(STDIN_FILENO);
			close(STDOUT_FILENO);
			close(STDERR_FILENO);
			watch_loop_partitions(number, !strcmp(argv[3], "ioctl09") ? 2 : 1);
		}
	}
	printf("[ltp-devices] guest_loop=%d unused=1 guest_fuse=1 btrfs_control=1 guest_ram0=%d guest_userfaultfd=%d guest_tun=%d original_argv_preserved=1\n",
	       number, ramdisk, userfaultfd, tun);
	fflush(stdout);
	execv(argv[1], argv + 1);
	CHECK(0);
}
