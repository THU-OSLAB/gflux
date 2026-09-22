/* SPDX-License-Identifier: GPL-2.0 */
/* Dedicated, explicitly exported scratch tree only; not a host root mount. */
#define main libc_regression_main
#include "linux-libc-init.c"
#undef main
#include <dirent.h>
#include <sys/mount.h>

static void print_file(const char *path)
{
	char bytes[1024];
	ssize_t count;
	int fd = open(path, O_RDONLY);

	CHECK(fd >= 0, path);
	while ((count = read(fd, bytes, sizeof(bytes))) > 0)
		CHECK(write(STDOUT_FILENO, bytes, count) == count, "print stats");
	CHECK(!count && !close(fd), "close stats");
}

static void test_hostfs(void)
{
	unsigned char output[8192], input[8192];
	struct stat st;
	struct dirent *entry;
	DIR *directory;
	int fd, i, found = 0;

	CHECK(!mkdir("/host", 0700) || errno == EEXIST, "host mountpoint");
	puts("[gflux-hostfs] mounting virtio-fs tag=gflux-test");
	CHECK(!mount("gflux-test", "/host", "virtiofs", MS_NODEV | MS_NOSUID, NULL),
	      "virtio-fs mount");
	for (i = 0; i < (int)sizeof(output); i++)
		output[i] = (unsigned char)(i * 37 + 11);
	fd = open("/host/gflux-io-test", O_CREAT | O_EXCL | O_RDWR, 0600);
	CHECK(fd >= 0, "hostfs create");
	CHECK(write(fd, output, sizeof(output)) == sizeof(output), "hostfs write");
	CHECK(!fsync(fd), "hostfs fsync");
	CHECK(!fstat(fd, &st) && st.st_size == sizeof(output), "hostfs stat");
	CHECK(pread(fd, input, sizeof(input), 0) == sizeof(input) &&
	      !memcmp(input, output, sizeof(input)), "hostfs read data");
	CHECK(!ftruncate(fd, 4097), "hostfs truncate");
	CHECK(!close(fd), "hostfs close");
	CHECK(!rename("/host/gflux-io-test", "/host/gflux-io-renamed"), "hostfs rename");
	directory = opendir("/host");
	CHECK(directory != NULL, "hostfs opendir");
	while ((entry = readdir(directory)))
		found |= !strcmp(entry->d_name, "gflux-io-renamed");
	CHECK(found && !closedir(directory), "hostfs readdir");
	CHECK(!unlink("/host/gflux-io-renamed"), "hostfs unlink");
	CHECK(!umount("/host"), "hostfs unmount");
	puts("[gflux-hostfs] passed: mount=1 create=1 write=1 fsync=1 read=1 stat=1 truncate=1 rename=1 readdir=1 unlink=1 unmount=1");
	print_file("/proc/gflux_dma");
	print_file("/proc/interrupts");
}

static void driver_control(const char *action, const char *device)
{
	char path[128];
	int fd;
	size_t length = strlen(device);

	CHECK(snprintf(path, sizeof(path), "/sys/bus/pci/drivers/virtio-pci/%s", action) > 0,
	      "driver control path");
	fd = open(path, O_WRONLY);
	CHECK(fd >= 0, "driver control open");
	CHECK(write(fd, device, length) == (ssize_t)length, action);
	CHECK(!close(fd), "driver control close");
}

static void test_device_reset(void)
{
	struct dirent *entry;
	char device[32] = {};
	unsigned int found = 0;
	long pins, maps, unmaps;
	DIR *directory = opendir("/sys/bus/pci/drivers/virtio-pci");
	FILE *stats;

	CHECK(directory != NULL, "virtio-pci driver directory");
	while ((entry = readdir(directory))) {
		if (!strchr(entry->d_name, ':'))
			continue;
		CHECK(strlen(entry->d_name) < sizeof(device), "PCI device name");
		strcpy(device, entry->d_name);
		found++;
	}
	CHECK(found == 1 && !closedir(directory), "single assigned PCI endpoint");
	driver_control("unbind", device);
	stats = fopen("/proc/gflux_dma", "r");
	CHECK(stats != NULL, "DMA stats open");
	CHECK(fscanf(stats, "pinned_page_refs %ld\nmap_calls %ld\nunmap_calls %ld",
		     &pins, &maps, &unmaps) == 3, "DMA stats parse");
	CHECK(!fclose(stats) && pins == 0 && maps == unmaps, "reset releases all DMA refs");
	puts("[gflux-hostfs] reset passed: pinned_page_refs=0 map_unmap_balanced=1");
	driver_control("bind", device);
	test_hostfs();
	puts("[gflux-hostfs] rebind passed: second_mount_io=1");
}

int main(int argc, char **argv)
{
	setbuf(stdout, NULL);
	setbuf(stderr, NULL);
	if (argc == 1) {
		CHECK(!mkdir("/proc", 0555) || errno == EEXIST, "proc mountpoint");
		CHECK(!mount("proc", "/proc", "proc", MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL), "proc mount");
		CHECK(!mkdir("/sys", 0555) || errno == EEXIST, "sysfs mountpoint");
		CHECK(!mount("sysfs", "/sys", "sysfs", MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL), "sysfs mount");
		test_hostfs();
		test_device_reset();
	}
	return libc_regression_main(argc, argv);
}
