// SPDX-License-Identifier: GPL-2.0
/* Guest-only LTP environment preparation; never configure host loop devices. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <linux/magic.h>
#include <linux/major.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"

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

int main(int argc, char **argv)
{
	struct gflux_path_snapshot snapshot = { };
	struct loop_info64 info;
	struct statfs filesystem;
	char name[32];
    int stats, directory, control, number, loop, ramdisk = 0;

	CHECK(argc >= 2 && argv[1][0] == '/');
	/* Fail before mknod if accidentally invoked outside our native test VM.
	 * A regular file with the same name cannot implement the snapshot ioctl.
	 */
	stats = open("/proc/gflux_path_stats", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	CHECK(stats >= 0 && !ioctl(stats, GFLUX_PATH_STATS_SNAPSHOT, &snapshot));
	CHECK(snapshot.version == GFLUX_PATH_STATS_VERSION && snapshot.tsc_hz);
	CHECK(!close(stats));
	directory = open("/dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	CHECK(directory >= 0 && !fstatfs(directory, &filesystem));
	CHECK(filesystem.f_type == TMPFS_MAGIC && geteuid() == 0);
	/* LTP's ordinary NTFS fallback uses a guest ntfs-3g process. This is
	 * unrelated to the host virtiofsd backend, which remains virtio-fs.
	 */
	node(directory, "fuse", S_IFCHR, makedev(MISC_MAJOR, FUSE_DEVICE_MINOR));
	node(directory, "btrfs-control", S_IFCHR, makedev(MISC_MAJOR, BTRFS_CONTROL_MINOR));
	node(directory, "loop-control", S_IFCHR, makedev(MISC_MAJOR, LOOP_CONTROL_MINOR));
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
	printf("[ltp-devices] guest_loop=%d unused=1 guest_fuse=1 btrfs_control=1 guest_ram0=%d original_argv_preserved=1\n",
	       number, ramdisk);
	fflush(stdout);
	execv(argv[1], argv + 1);
	CHECK(0);
}
