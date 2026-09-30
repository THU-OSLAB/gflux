/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/memfd.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/path_stats.h"
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/exec_image.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s errno=%d\n", __func__, __LINE__, #c, errno); _exit(2); } } while (0)
#define PAGE 4096UL
#define ROUNDS 64
static const unsigned char original[] = {0xb8, SYS_getpid, 0, 0, 0, 0x0f, 0x05, 0xc3};
static const unsigned char answer42[] = {0xb8, 42, 0, 0, 0, 0xc3};
static int expected_image;

static uint64_t ticks(void)
{
	unsigned int lo, hi;
	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return (uint64_t)hi << 32 | lo;
}

static void timeout_handler(int signal) { (void)signal; _exit(124); }

static int source_file(unsigned int pages, int sealed)
{
	unsigned char block[PAGE];
	int fd = syscall(SYS_memfd_create, "gflux-image-source", MFD_CLOEXEC | MFD_ALLOW_SEALING);

	CHECK(fd >= 0);
	memset(block, 0x90, sizeof(block));
	memcpy(block, original, sizeof(original));
	/* Nonzero file offset exercises VMA split/COW anonymous-rmap indices. */
	for (unsigned int i = 0; i <= pages; i++)
		CHECK(write(fd, block, sizeof(block)) == sizeof(block));
	if (sealed)
		CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
	return fd;
}

static int image_mapping(const void *pointer)
{
	FILE *maps = fopen("/proc/self/maps", "r");
	char line[512];
	unsigned long first, last, address = (unsigned long)pointer;
	int found = -1;

	CHECK(maps);
	while (fgets(line, sizeof(line), maps))
		if (sscanf(line, "%lx-%lx", &first, &last) == 2 && address >= first && address < last) {
			found = strstr(line, "gflux-exec-image") != NULL;
			break;
		}
	CHECK(!fclose(maps) && found >= 0);
	return found;
}

static unsigned char *map_code(int fd, unsigned int pages)
{
	unsigned char *code = mmap(NULL, pages * PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, PAGE);

	CHECK(code != MAP_FAILED);
	return code;
}

static long invoke(unsigned char *code) { return ((long (*)(void))code)(); }
static void reap(pid_t child)
{
	int result;
	CHECK(waitpid(child, &result, 0) == child && WIFEXITED(result) && !WEXITSTATUS(result));
}

static void check_file_backing(unsigned char *code)
{
	FILE *file = fopen("/proc/self/smaps", "r");
	char line[512];
	unsigned long first, last, amount;
	int matching = 0, checked = 0;

	CHECK(file);
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "%lx-%lx", &first, &last) == 2)
			matching = (uintptr_t)code >= first && (uintptr_t)code < last;
		else if (matching && sscanf(line, "Anonymous: %lu kB", &amount) == 1) {
			CHECK(!amount);
			checked = 1;
		}
	}
	CHECK(checked && !ferror(file) && !fclose(file));
}

static void check_absent_ptes(unsigned char *code, unsigned int pages)
{
	int fd = open("/proc/self/pagemap", O_RDONLY);
	uint64_t entry;

	CHECK(fd >= 0);
	for (unsigned int i = 0; i < pages; i++) {
		CHECK(pread(fd, &entry, sizeof(entry), ((uintptr_t)code / PAGE + i) * 8) == sizeof(entry));
		CHECK(!(entry & (1ULL << 63)));
	}
	CHECK(!close(fd));
}

static void noexec_source(void)
{
	const char *directory = "/dev/gflux-image-noexec";
	const char *path = "/dev/gflux-image-noexec/code";
	int target;

	/* Internal memfds cannot be bind-mounted. Exercise the ordinary-file
	 * fallback on a real noexec mount instead; it must retain that policy.
	 */
	CHECK(!mkdir(directory, 0700));
	CHECK(!mount("tmpfs", directory, "tmpfs", MS_NOEXEC, "size=64k"));
	target = open(path, O_CREAT | O_RDWR, 0600);
	CHECK(target >= 0 && !ftruncate(target, PAGE));
	CHECK(write(target, original, sizeof(original)) == sizeof(original));
	CHECK(!close(target));
	target = open(path, O_RDONLY);
	CHECK(target >= 0);
	errno = 0;
	CHECK(mmap(NULL, PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, target, 0) == MAP_FAILED);
	CHECK(errno == EACCES);
	CHECK(!close(target) && !unlink(path) && !umount(directory) && !rmdir(directory));
	puts("IMAGE_TEST noexec-source passed: fallback_mount_policy=1");
}

static void basic(void)
{
	int fd = source_file(3, 1), ready[2], proceed[2];
	unsigned char *code = map_code(fd, 3), bytes[sizeof(original)];
	char token;

	CHECK(image_mapping(code) == expected_image);
	for (unsigned int i = 0; i < 3; i++) CHECK(invoke(code + i * PAGE) == getpid());
	if (expected_image) check_file_backing(code);
	CHECK(!pipe(ready) && !pipe(proceed));
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		close(ready[0]); close(proceed[1]);
		/* Parent touched every page; a refaultable child copies none of them. */
		if (expected_image) check_absent_ptes(code, 3);
		CHECK(invoke(code + PAGE) == getpid());
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_WRITE));
		CHECK(!image_mapping(code + PAGE));
		CHECK(!memcmp(code + PAGE, original, sizeof(original)));
		memcpy(code + PAGE, answer42, sizeof(answer42));
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_EXEC));
		CHECK(invoke(code + PAGE) == 42);
		CHECK(write(ready[1], "r", 1) == 1);
		CHECK(read(proceed[0], &token, 1) == 1);
		/* Parent discarded its records and first mapping; ours remain live. */
		CHECK(invoke(code) == getpid() && invoke(code + 2 * PAGE) == getpid());
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_WRITE));
		CHECK(!madvise(code + PAGE, PAGE, MADV_DONTNEED));
		CHECK(!memcmp(code + PAGE, original, sizeof(original)));
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_EXEC));
		CHECK(invoke(code + PAGE) == getpid());
		_exit(0);
	}
	close(ready[1]); close(proceed[0]);
	CHECK(read(ready[0], &token, 1) == 1);
	CHECK(invoke(code + PAGE) == getpid());
	CHECK(!munmap(code, PAGE));
	CHECK(write(proceed[1], "g", 1) == 1);
	reap(child);
	CHECK(pread(fd, bytes, sizeof(bytes), 2 * PAGE) == sizeof(bytes));
	CHECK(!memcmp(bytes, original, sizeof(bytes)));
	CHECK(ftruncate(fd, PAGE) == -1 && errno == EPERM);
	CHECK(!munmap(code + PAGE, 2 * PAGE));
	CHECK(!close(fd));
	puts("IMAGE_TEST basic passed: fork=1 parent_child_cow=1 private_records=1 source_refault=1 offsets=1 seals=1");
}

static void mutable_file(void)
{
	int fd = source_file(1, 0);
	unsigned char *code = map_code(fd, 1);

	CHECK(!image_mapping(code));
	CHECK(invoke(code) == getpid());
	CHECK(!ftruncate(fd, 0) && !ftruncate(fd, 2 * PAGE));
	CHECK(pwrite(fd, answer42, sizeof(answer42), PAGE) == sizeof(answer42));
	CHECK(invoke(code) == 42);
	CHECK(!munmap(code, PAGE) && !close(fd));
	puts("IMAGE_TEST mutable passed: fallback=1 truncate_refault=1");
}

static void fixed_mapping(void)
{
	int fd = source_file(3, 1);
	unsigned char *region = mmap(NULL, 3 * PAGE, PROT_READ, MAP_PRIVATE, fd, PAGE);
	unsigned char *code;

	CHECK(region != MAP_FAILED);
	/* A loader reserves a larger file range, then overlays its RX segment.
	 * The temporary R mapping can merge with both adjacent source VMAs.
	 */
	code = mmap(region + PAGE, PAGE, PROT_READ | PROT_EXEC,
		    MAP_PRIVATE | MAP_FIXED, fd, 2 * PAGE);
	CHECK(code == region + PAGE && image_mapping(code) == expected_image);
	CHECK(!memcmp(region, original, sizeof(original)));
	CHECK(!memcmp(region + 2 * PAGE, original, sizeof(original)));
	CHECK(invoke(code) == getpid());
	if (expected_image) check_file_backing(code);
	errno = 0;
	CHECK(mmap(code, PAGE, PROT_READ | PROT_EXEC,
		   MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, 2 * PAGE) == MAP_FAILED);
	CHECK(errno == EEXIST && invoke(code) == getpid());
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		if (expected_image) check_absent_ptes(code, 1);
		CHECK(invoke(code) == getpid());
		CHECK(!mprotect(code, PAGE, PROT_READ | PROT_WRITE));
		CHECK(!memcmp(code, original, sizeof(original)));
		memcpy(code, answer42, sizeof(answer42));
		CHECK(!mprotect(code, PAGE, PROT_READ | PROT_EXEC));
		CHECK(invoke(code) == 42);
		_exit(0);
	}
	reap(child);
	CHECK(invoke(code) == getpid());
	CHECK(!munmap(region, 3 * PAGE) && !close(fd));
	puts("IMAGE_TEST fixed passed: subrange=1 offsets=1 noreplace=1 fork_cow=1");
}

static void libc_image(int single_page)
{
	Dl_info info;
	Elf64_Ehdr header;
	Elf64_Phdr segment;
	unsigned long page_offset = 0, map_size = 0, image_base = 0;
	unsigned long symbol;
	unsigned char bytes[sizeof(answer42)], *code, *function, *page;
	unsigned char *change;
	unsigned long change_size;
	int fd;

	CHECK(dladdr((void *)getpid, &info) && info.dli_fname && info.dli_fbase);
	CHECK(image_mapping((void *)getpid) == expected_image);
	if (expected_image) check_file_backing((void *)getpid);
	errno = 0;
	CHECK(open(info.dli_fname, O_WRONLY) == -1 && errno == EROFS);
	fd = open(info.dli_fname, O_RDONLY);
	CHECK(fd >= 0 && pread(fd, &header, sizeof(header), 0) == sizeof(header));
	CHECK(!memcmp(header.e_ident, ELFMAG, SELFMAG) && header.e_phentsize == sizeof(segment));
	symbol = (uintptr_t)getpid - (uintptr_t)info.dli_fbase;
	for (unsigned int i = 0; i < header.e_phnum; i++) {
		CHECK(pread(fd, &segment, sizeof(segment), header.e_phoff + i * sizeof(segment)) == sizeof(segment));
		if (segment.p_type != PT_LOAD || !(segment.p_flags & PF_X) ||
		    symbol < segment.p_vaddr || symbol >= segment.p_vaddr + segment.p_filesz)
			continue;
		page_offset = segment.p_offset & ~(PAGE - 1);
		image_base = segment.p_vaddr & ~(PAGE - 1);
		map_size = (segment.p_vaddr + segment.p_filesz + PAGE - 1) / PAGE * PAGE - image_base;
		break;
	}
	CHECK(map_size);
	code = mmap(NULL, map_size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, page_offset);
	CHECK(code != MAP_FAILED && image_mapping(code) == expected_image);
	function = code + symbol - image_base;
	page = (void *)((uintptr_t)function & ~(PAGE - 1));
	change = single_page ? page : code;
	change_size = single_page ? PAGE : map_size;
	CHECK(pread(fd, bytes, sizeof(bytes), page_offset + symbol - image_base) == sizeof(bytes));
	CHECK(invoke(function) == getpid());
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		if (expected_image) check_absent_ptes(page, 1);
		CHECK(invoke(function) == getpid());
		CHECK(!mprotect(change, change_size, PROT_READ | PROT_WRITE));
		CHECK(!memcmp(function, bytes, sizeof(bytes)));
		memcpy(function, answer42, sizeof(answer42));
		CHECK(!mprotect(change, change_size, PROT_READ | PROT_EXEC));
		CHECK(invoke(function) == 42);
		CHECK(!mprotect(change, change_size, PROT_READ | PROT_WRITE));
		CHECK(!madvise(change, change_size, MADV_DONTNEED));
		CHECK(!memcmp(function, bytes, sizeof(bytes)));
		CHECK(!mprotect(change, change_size, PROT_READ | PROT_EXEC));
		CHECK(invoke(function) == getpid());
		_exit(0);
	}
	reap(child);
	CHECK(invoke(function) == getpid());
	CHECK(!munmap(code, map_size) && !close(fd));
	printf("IMAGE_TEST %s passed: actual_libc=1 readonly=1 fork_cow=1 original_file_refault=1\n",
		single_page ? "libc-page" : "libc");
}

static void export_policy(void)
{
	int root = open("/", O_PATH | O_DIRECTORY), writable = open("/dev", O_PATH | O_DIRECTORY);

	CHECK(root >= 0 && writable >= 0);
	CHECK(!syscall(SYS_arch_prctl, ARCH_GFLUX_IMMUTABLE_EXEC, root));
	CHECK(!syscall(SYS_arch_prctl, ARCH_GFLUX_IMMUTABLE_EXEC, root));
	errno = 0;
	CHECK(syscall(SYS_arch_prctl, ARCH_GFLUX_IMMUTABLE_EXEC, writable) == -1 && errno == EINVAL);
	errno = 0;
	CHECK(syscall(SYS_arch_prctl, ARCH_GFLUX_IMMUTABLE_EXEC, ~0UL) == -1 && errno == EBADF);
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		CHECK(!setuid(65534));
		errno = 0;
		CHECK(syscall(SYS_arch_prctl, ARCH_GFLUX_IMMUTABLE_EXEC, root) == -1 && errno == EPERM);
		_exit(0);
	}
	reap(child);
	CHECK(!close(root) && !close(writable));
	puts("IMAGE_TEST export-policy passed: idempotent=1 writable_rejected=1 fd_bounds=1 privilege=1");
}

static void closed_source(void)
{
	int fd = source_file(1, 1), proceed[2];
	unsigned char *code = map_code(fd, 1);
	char token;

	CHECK(image_mapping(code) == expected_image && !close(fd));
	CHECK(!pipe(proceed));
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		close(proceed[1]);
		CHECK(read(proceed[0], &token, 1) == 1);
		CHECK(invoke(code) == getpid());
		CHECK(!mprotect(code, PAGE, PROT_READ | PROT_WRITE));
		CHECK(!memcmp(code, original, sizeof(original)));
		memcpy(code, answer42, sizeof(answer42));
		CHECK(!mprotect(code, PAGE, PROT_READ | PROT_EXEC));
		CHECK(invoke(code) == 42);
		_exit(0);
	}
	close(proceed[0]);
	CHECK(!munmap(code, PAGE));
	CHECK(write(proceed[1], "g", 1) == 1 && !close(proceed[1]));
	reap(child);
	puts("IMAGE_TEST closed-source passed: no_fd=1 parent_unmapped=1 child_fault=1 private_version=1");
}

static void unsafe_code(void)
{
	static const unsigned char bad[] = {0x31, 0xc0, 0x31, 0xc9, 0x31, 0xd2, 0x0f, 0x01, 0xef, 0xc3};
	unsigned char bytes[PAGE];
	int fd = syscall(SYS_memfd_create, "gflux-image-unsafe", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	memset(bytes, 0x90, sizeof(bytes));
	memcpy(bytes, bad, sizeof(bad));
	CHECK(fd >= 0 && write(fd, bytes, PAGE) == PAGE);
	CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
	unsigned char *code = mmap(NULL, PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
	if (code == MAP_FAILED) CHECK(errno == ENOEXEC);
	else {
		pid_t child = fork();
		int result;
		CHECK(child >= 0);
		if (!child) { CHECK(!prctl(PR_SET_DUMPABLE, 0)); invoke(code); _exit(3); }
		CHECK(waitpid(child, &result, 0) == child && WIFSIGNALED(result) && WTERMSIG(result) == SIGILL);
		CHECK(!munmap(code, PAGE));
	}
	CHECK(!close(fd));
	puts("IMAGE_TEST unsafe passed: sealed_source_not_trusted_without_validation=1");
}

static void boundaries(void)
{
	static volatile const unsigned char sensitive[2][3] = {
		{ 0x0f, 0x01, 0xef }, { 0x0f, 0xae, 0xd8 },
	};
	static const unsigned char ordinary[] = { 0xb8, 1, 0, 0, 0, 0x48, 0x8d, 0x40, 0x29, 0xc3 };
	unsigned int rejected = 0;

	for (unsigned int order = 0; order < 2; order++) {
		unsigned char *code = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		CHECK(code != MAP_FAILED);
		memset(code, 0x90, 2 * PAGE);
		/* mov $1,%eax; lea 41(%rax),%rax; ret, with LEA split at the page. */
		memcpy(code + PAGE - 8, ordinary, sizeof(ordinary));
		CHECK(!mprotect(code + order * PAGE, PAGE, PROT_READ | PROT_EXEC));
		CHECK(!mprotect(code + (1 - order) * PAGE, PAGE, PROT_READ | PROT_EXEC));
		CHECK(invoke(code + PAGE - 8) == 42);
		CHECK(!munmap(code, 2 * PAGE));
		for (unsigned int kind = 0; kind < 2; kind++)
			for (unsigned int split = 1; split <= 2; split++) {
				code = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				CHECK(code != MAP_FAILED);
				memset(code, 0x90, 2 * PAGE);
				for (unsigned int i = 0; i < 3; i++)
					code[PAGE - split + i] = sensitive[kind][i];
				unsigned long entry = PAGE - split - (kind ? 1 : 0) - 6;
				memcpy(code + entry, (unsigned char[]){0x31,0xc0,0x31,0xc9,0x31,0xd2}, 6);
				if (kind) code[PAGE - split - 1] = 0xf3;
				code[PAGE - split + 3] = 0xc3;
				errno = 0;
				if (mprotect(code + order * PAGE, PAGE, PROT_READ | PROT_EXEC)) {
					CHECK(errno == ENOEXEC);
				} else {
					errno = 0;
					if (mprotect(code + (1 - order) * PAGE, PAGE, PROT_READ | PROT_EXEC)) {
						CHECK(errno == ENOEXEC);
					} else {
						/* RX may now retain NX/XOL for a mixed-data page.
						 * Admission success must not expose the sensitive op.
						 */
						pid_t child = fork();
						int result;
						CHECK(child >= 0);
						if (!child) { CHECK(!prctl(PR_SET_DUMPABLE, 0)); invoke(code + entry); _exit(3); }
						CHECK(waitpid(child, &result, 0) == child && WIFSIGNALED(result) && WTERMSIG(result) == SIGILL);
					}
				}
				rejected++;
				CHECK(!munmap(code, 2 * PAGE));
			}
	}
	CHECK(rejected == 8);
	puts("IMAGE_TEST boundaries passed: ordinary_split_exec=2 sensitive_split_blocked=8");
}

static void mixed_code(void)
{
	static volatile const unsigned char invalid[] = { 0x62,0x4d,0xab,0xab,0xe6 };
	static volatile const unsigned char forbidden[] = { 0x31,0xc0,0x31,0xc9,0x31,0xd2,0x0f,0x01,0xef,0xc3 };
	unsigned char *bytes = malloc(3 * PAGE), *code;
	int fd = syscall(SYS_memfd_create, "mixed-image", MFD_ALLOW_SEALING | MFD_CLOEXEC);
	CHECK(bytes && fd >= 0);
	memset(bytes, 0x90, 3 * PAGE);
	for (unsigned int i = 0; i < 3; i++) memcpy(bytes + i * PAGE, original, sizeof(original));
	for (unsigned int i = 0; i < sizeof(invalid); i++) bytes[PAGE + 64 + i] = invalid[i];
	for (unsigned int i = 0; i < sizeof(forbidden); i++) bytes[PAGE + 128 + i] = forbidden[i];
	CHECK(write(fd, bytes, 3 * PAGE) == 3 * PAGE);
	CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
	code = mmap(NULL, 3 * PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
	CHECK(code != MAP_FAILED && image_mapping(code) == expected_image);
	CHECK(!memcmp(code, bytes, 3 * PAGE)); /* No partial B patches or corrupted constants. */
	for (unsigned int i = 0; i < 3; i++) CHECK(invoke(code + i * PAGE) == getpid());
	pid_t child = fork();
	int result;
	CHECK(child >= 0);
	if (!child) {
		CHECK(invoke(code + PAGE) == getpid());
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_WRITE));
		memcpy(code + PAGE, answer42, sizeof(answer42));
		CHECK(!mprotect(code + PAGE, PAGE, PROT_READ | PROT_EXEC));
		CHECK(invoke(code + PAGE) == 42);
		_exit(0);
	}
	reap(child);
	CHECK(invoke(code + PAGE) == getpid() && !memcmp(code, bytes, 3 * PAGE));
	child = fork();
	CHECK(child >= 0);
	if (!child) { CHECK(!prctl(PR_SET_DUMPABLE, 0)); invoke(code + PAGE + 128); _exit(3); }
	CHECK(waitpid(child, &result, 0) == child && WIFSIGNALED(result) && WTERMSIG(result) == SIGILL);
	CHECK(!munmap(code, 3 * PAGE) && !close(fd));
	free(bytes);
	puts("IMAGE_TEST mixed passed: original_bytes=1 native_syscall=1 xol_code=1 fork_cow=1 sensitive_sigill=1");
}

struct uffd_case { int fd; unsigned char *code; atomic_int done; };
static void *minor_reader(void *argument)
{
	struct uffd_case *test = argument;
	struct pollfd pollfd = { .fd = test->fd, .events = POLLIN };
	struct uffd_msg message;
	struct uffdio_continue next = { .range = { .start = (unsigned long)test->code, .len = PAGE } };

	CHECK(poll(&pollfd, 1, 5000) == 1 && pollfd.revents == POLLIN);
	CHECK(read(test->fd, &message, sizeof(message)) == sizeof(message));
	CHECK(message.event == UFFD_EVENT_PAGEFAULT && (message.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_MINOR));
	CHECK(!ioctl(test->fd, UFFDIO_CONTINUE, &next) && next.mapped == PAGE);
	atomic_store(&test->done, 1);
	return NULL;
}

static void uffd_minor(void)
{
	int file = source_file(1, 1);
	struct uffd_case test = { .code = map_code(file, 1) };
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_MINOR_SHMEM };
	struct uffdio_register reg = { .range = { .start = (unsigned long)test.code, .len = PAGE }, .mode = UFFDIO_REGISTER_MODE_MINOR };
	pthread_t reader;

	CHECK(image_mapping(test.code) == expected_image);
	int pagemap = open("/proc/self/pagemap", O_RDONLY);
	uint64_t entry;
	CHECK(pagemap >= 0 && pread(pagemap, &entry, 8, ((uintptr_t)test.code / PAGE) * 8) == 8);
	CHECK(!(entry & (1ULL << 63)));
	/* The image-enabled initial mmap has not faulted its new PTE yet. */
	CHECK(expected_image);
	test.fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
	CHECK(test.fd >= 0 && !ioctl(test.fd, UFFDIO_API, &api));
	CHECK(api.features & UFFD_FEATURE_MINOR_SHMEM);
	CHECK(!ioctl(test.fd, UFFDIO_REGISTER, &reg));
	CHECK(!pthread_create(&reader, NULL, minor_reader, &test));
	CHECK(pread(pagemap, &entry, 8, ((uintptr_t)test.code / PAGE) * 8) == 8);
	CHECK(!(entry & (1ULL << 63)));
	CHECK(invoke(test.code) == getpid());
	CHECK(!pthread_join(reader, NULL) && atomic_load(&test.done));
	CHECK(!close(pagemap));
	CHECK(!close(test.fd) && !munmap(test.code, PAGE) && !close(file));
	puts("IMAGE_TEST uffd-minor passed: event=1 continue=1 admitted_backing=1");
}

static int compare(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return (x > y) - (x < y);
}

static void bench(unsigned int pages, unsigned int child_pages)
{
	struct shared { uint64_t entry, work; } *shared;
	uint64_t parent[ROUNDS], first[ROUNDS], work[ROUNDS], total[ROUNDS];
	int fd = source_file(pages, 1);
	uint64_t map_begin = ticks();
	unsigned char *code = map_code(fd, pages);
	uint64_t map_ticks = ticks() - map_begin, warm_begin, warm_ticks;

	CHECK(image_mapping(code) == expected_image);
	shared = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(shared != MAP_FAILED);
	warm_begin = ticks();
	for (unsigned int i = 0; i < pages; i++) CHECK(invoke(code + i * PAGE) == getpid());
	warm_ticks = ticks() - warm_begin;
	for (unsigned int i = 0; i < ROUNDS; i++) {
		uint64_t begin = ticks();
		pid_t child = fork();
		uint64_t returned = ticks();

		CHECK(child >= 0);
		if (!child) {
			shared->entry = returned - begin;
			uint64_t start = ticks();
			for (unsigned int page = 0; page < child_pages; page++)
				CHECK(invoke(code + page * PAGE) == getpid());
			shared->work = ticks() - start;
			_exit(0);
		}
		parent[i] = returned - begin;
		reap(child);
		total[i] = ticks() - begin;
		first[i] = shared->entry;
		work[i] = shared->work;
	}
	qsort(parent, ROUNDS, sizeof(*parent), compare);
	qsort(first, ROUNDS, sizeof(*first), compare);
	qsort(work, ROUNDS, sizeof(*work), compare);
	qsort(total, ROUNDS, sizeof(*total), compare);
	printf("IMAGE_BENCH image=%d pages=%u child_pages=%u samples=%u parent=%"PRIu64" child_entry=%"PRIu64" child_work=%"PRIu64" fork_work_wait=%"PRIu64" parent_p95=%"PRIu64" map=%"PRIu64" parent_warm=%"PRIu64" unit=tsc_ticks\n",
		expected_image, pages, child_pages, ROUNDS, parent[ROUNDS/2], first[ROUNDS/2],
		work[ROUNDS/2], total[ROUNDS/2], parent[(ROUNDS-1)*95/100], map_ticks, warm_ticks);
	CHECK(!munmap(code, pages * PAGE) && !munmap(shared, PAGE) && !close(fd));
}

static void write_setting(const char *name, const char *value)
{
	int fd = open(name, O_WRONLY | O_CLOEXEC);
	CHECK(fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value));
	CHECK(!close(fd));
}

static void fail_nth(void)
{
	struct gflux_path_snapshot snapshot = { };
	int stats = open("/proc/gflux_path_stats", O_RDONLY | O_CLOEXEC);
	unsigned int failures = 0, fallback = 0, converted = 0;

	/* Only an explicitly configured guest validation image may inject. */
	CHECK(expected_image && stats >= 0 && !ioctl(stats, GFLUX_PATH_STATS_SNAPSHOT, &snapshot));
	CHECK(snapshot.version == GFLUX_PATH_STATS_VERSION && !close(stats));
	CHECK(!mkdir("/dev/image-fault", 0700));
	CHECK(!mount("debugfs", "/dev/image-fault", "debugfs", 0, NULL));
	write_setting("/dev/image-fault/failslab/probability", "0");
	write_setting("/dev/image-fault/failslab/interval", "1");
	write_setting("/dev/image-fault/failslab/times", "-1");
	write_setting("/dev/image-fault/failslab/space", "0");
	write_setting("/dev/image-fault/failslab/ignore-gfp-wait", "N");
	int fd = source_file(4, 1), inject = open("/proc/self/fail-nth", O_WRONLY | O_CLOEXEC);
	CHECK(inject >= 0);
	for (unsigned int nth = 1; nth <= 128; nth++) {
		char number[16];
		int length = snprintf(number, sizeof(number), "%u", nth);
		CHECK(write(inject, number, length) == length);
		unsigned char *code = mmap(NULL, 4 * PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, PAGE);
		int error = errno;
		CHECK(write(inject, "0", 1) == 1);
		if (code == MAP_FAILED) { CHECK(error == ENOMEM); failures++; }
		else {
			CHECK(invoke(code) == getpid());
			if (image_mapping(code)) converted++; else fallback++;
			CHECK(!munmap(code, 4 * PAGE));
		}
		code = map_code(fd, 4);
		CHECK(image_mapping(code) && invoke(code) == getpid());
		CHECK(!munmap(code, 4 * PAGE));
	}
	CHECK(failures && converted && fallback);
	CHECK(!close(inject) && !close(fd) && !umount("/dev/image-fault"));
	printf("IMAGE_TEST fail-nth passed: failures=%u fallback=%u converted=%u recovery=128\n",
		failures, fallback, converted);
}

int main(int argc, char **argv)
{
	cpu_set_t allowed, pinned;
	int cpu;

	CHECK(argc >= 3);
	expected_image = atoi(argv[2]);
	CHECK(expected_image == 0 || expected_image == 1);
	CHECK(signal(SIGALRM, timeout_handler) != SIG_ERR);
	alarm(60);
	CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed));
	for (cpu = 0; cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &allowed); cpu++);
	CHECK(cpu < CPU_SETSIZE);
	CPU_ZERO(&pinned); CPU_SET(cpu, &pinned);
	CHECK(!sched_setaffinity(0, sizeof(pinned), &pinned));
	if (!strcmp(argv[1], "basic")) basic();
	else if (!strcmp(argv[1], "noexec-source")) noexec_source();
	else if (!strcmp(argv[1], "mutable")) mutable_file();
	else if (!strcmp(argv[1], "fixed")) fixed_mapping();
	else if (!strcmp(argv[1], "libc")) libc_image(0);
	else if (!strcmp(argv[1], "libc-page")) libc_image(1);
	else if (!strcmp(argv[1], "export-policy")) export_policy();
	else if (!strcmp(argv[1], "closed-source")) closed_source();
	else if (!strcmp(argv[1], "unsafe")) unsafe_code();
	else if (!strcmp(argv[1], "boundaries")) boundaries();
	else if (!strcmp(argv[1], "mixed")) mixed_code();
	else if (!strcmp(argv[1], "uffd-minor")) uffd_minor();
	else if (!strcmp(argv[1], "fail-nth")) fail_nth();
	else if (!strcmp(argv[1], "bench")) {
		CHECK(argc == 5);
		unsigned int pages = strtoul(argv[3], NULL, 10), child_pages = strtoul(argv[4], NULL, 10);
		CHECK(pages && pages <= 1024 && child_pages <= pages);
		bench(pages, child_pages);
	} else CHECK(0);
	return 0;
}
