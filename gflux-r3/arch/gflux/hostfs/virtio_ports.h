/* SPDX-License-Identifier: GPL-2.0 */
/* Named bootstrap ports, discovered via sysfs after VIRTIO PORT_NAME. */
static void open_virtio_ports(const char *const names[], int ports[],
			      unsigned int count, unsigned char expected_hello)
{
	unsigned int ready = 0, attempt;
	unsigned int all;

	REQUIRE(count && count < 32, "virtio port count");
	all = (1U << count) - 1;

	REQUIRE(!mkdir("/gflux-sys", 0700), "virtio sysfs directory");
	REQUIRE(!mount("sysfs", "/gflux-sys", "sysfs", MS_RDONLY | MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL), "virtio sysfs");
	for (attempt = 0; ready != all && attempt < 10000; attempt++) {
		DIR *dir = opendir("/gflux-sys/class/virtio-ports");
		struct dirent *entry;

		while (dir && (entry = readdir(dir))) {
			char path[PATH_MAX], name[64], node[64];
			unsigned int major, minor, i;
			FILE *file;

			if (entry->d_name[0] == '.') continue;
			REQUIRE(snprintf(path, sizeof(path), "/gflux-sys/class/virtio-ports/%s/name", entry->d_name) < (int)sizeof(path), "virtio name path");
			file = fopen(path, "r");
			if (!file) continue; /* PORT_NAME can follow DEVICE_ADD. */
			if (!fgets(name, sizeof(name), file)) { fclose(file); continue; }
			fclose(file);
			name[strcspn(name, "\n")] = 0;
			for (i = 0; i < count; i++) {
				if (ports[i] >= 0 || strcmp(name, names[i])) continue;
				REQUIRE(snprintf(path, sizeof(path), "/gflux-sys/class/virtio-ports/%s/dev", entry->d_name) < (int)sizeof(path), "virtio dev path");
				file = fopen(path, "r");
				REQUIRE(file && fscanf(file, "%u:%u", &major, &minor) == 2, "virtio device number");
				fclose(file);
				snprintf(node, sizeof(node), "/gflux-stream-%u", i);
				REQUIRE(!mknod(node, S_IFCHR | 0600, makedev(major, minor)), "virtio device node");
				ports[i] = open(node, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
				REQUIRE(ports[i] >= 0, "virtio port open");
			}
		}
		if (dir) closedir(dir);
		for (unsigned int i = 0; i < count; i++) {
			unsigned char hello;
			ssize_t got;
			if (ports[i] < 0 || (ready & (1U << i))) continue;
			got = read(ports[i], &hello, 1);
			if (got == 1) {
				REQUIRE(hello == expected_hello, "virtio protocol hello");
				ready |= 1U << i;
			} else REQUIRE(!got || errno == EAGAIN || errno == EINTR, "virtio hello read");
		}
		if (ready != all) usleep(1000);
	}
	REQUIRE(ready == all, "virtio ports ready");
	REQUIRE(!umount("/gflux-sys") && !rmdir("/gflux-sys"), "virtio sysfs cleanup");
}
