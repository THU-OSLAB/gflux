/* SPDX-License-Identifier: GPL-2.0 */
/* Exercise the existing Flux maps query ABI through its native procfs hook. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct query {
	uint64_t size, flags, address, start, end, permissions, page_size, offset, inode;
	uint32_t major, minor, name_size, build_id_size;
	uint64_t name_address, build_id_address;
};
#define QUERY _IOWR('f', 17, struct query)
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "MAPS_QUERY line=%d errno=%d: %s\n", __LINE__, errno, #c); exit(2); } } while (0)

int main(void)
{
	int maps = open("/proc/self/maps", O_RDONLY);
	int file = open("/tmp/maps-query", O_CREAT | O_TRUNC | O_RDWR, 0600);
	char *page, *name;
	struct query q;

	CHECK(maps >= 0 && file >= 0 && !ftruncate(file, 4096));
	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, file, 0);
	name = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(page != MAP_FAILED && name != MAP_FAILED);
	q = (struct query) { .size = sizeof(q), .address = (uintptr_t)page,
		.name_size = 4096, .name_address = (uintptr_t)name };
	/* name is deliberately untouched: the kernel copy-out must fault it in. */
	CHECK(!ioctl(maps, QUERY, &q));
	CHECK(q.start <= (uintptr_t)page && q.end >= (uintptr_t)page + 4096);
	CHECK((q.permissions & 3) == 3 && q.inode && q.name_size > 1 && q.name_size <= 4096);
	CHECK(name[q.name_size - 1] == 0);
	q.name_address = 1;
	q.name_size = 4096;
	CHECK(ioctl(maps, QUERY, &q) < 0 && errno == EFAULT);
	q.name_address = 0;
	q.name_size = 0;
	q.flags = 1ULL << 63;
	CHECK(ioctl(maps, QUERY, &q) < 0 && errno == EINVAL);
	CHECK(!close(maps) && !close(file));
	CHECK(!munmap(page, 4096) && !munmap(name, 4096));
	CHECK(!unlink("/tmp/maps-query"));
	puts("MAPS_QUERY passed: native_hook=1 cold_copyout=1 permissions=1 bad_pointer=1");
	return 0;
}
