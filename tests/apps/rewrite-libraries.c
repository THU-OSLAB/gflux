/* SPDX-License-Identifier: GPL-2.0 */
/* Admit real ELF executable segments without executing optional ISA paths. */
#define _GNU_SOURCE
#include <elf.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { perror(#x); exit(2); } } while (0)

static uint64_t ticks(void)
{
	unsigned int low, high;
	asm volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
	return (uint64_t)high << 32 | low;
}

static unsigned long anonymous_kb(const void *address)
{
	FILE *file = fopen("/proc/self/smaps", "r");
	char line[512];
	unsigned long start, end, value, result = 0;
	int match = 0;

	CHECK(file);
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "%lx-%lx", &start, &end) == 2)
			match = (uintptr_t)address >= start && (uintptr_t)address < end;
		else if (match && sscanf(line, "Anonymous: %lu kB", &value) == 1)
			result = value;
	}
	CHECK(!ferror(file) && !fclose(file));
	return result;
}

int main(int argc, char **argv)
{
	unsigned int segments = 0;
	int measure = getenv("GFLUX_REWRITE_MEASURE") != NULL;
	CHECK(argc > 1);
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int i = 1; i < argc; i++) {
		Elf64_Ehdr elf;
		struct stat st;
		int fd = open(argv[i], O_RDONLY | O_CLOEXEC);
		CHECK(fd >= 0 && !fstat(fd, &st));
		CHECK(pread(fd, &elf, sizeof(elf), 0) == sizeof(elf));
		CHECK(elf.e_ident[EI_CLASS] == ELFCLASS64 && elf.e_machine == EM_X86_64 &&
		      elf.e_phentsize == sizeof(Elf64_Phdr) && elf.e_phnum && elf.e_phnum < 128);
		for (unsigned int ph = 0; ph < elf.e_phnum; ph++) {
			Elf64_Phdr header;
			CHECK(pread(fd, &header, sizeof(header),
				elf.e_phoff + ph * sizeof(header)) == sizeof(header));
			if (header.p_type != PT_LOAD || !(header.p_flags & PF_X)) continue;
			CHECK(header.p_filesz && header.p_offset < (unsigned long)st.st_size &&
			      header.p_filesz <= (unsigned long)st.st_size - header.p_offset);
			size_t offset = header.p_offset & ~4095UL;
			size_t size = (header.p_filesz + (header.p_offset & 4095) + 4095) & ~4095UL;
			unsigned char *original = NULL;
			if (measure) {
				size_t backed = size;
				if (backed > (size_t)st.st_size - offset) backed = st.st_size - offset;
				original = calloc(1, size);
				CHECK(original && pread(fd, original, backed, offset) == (ssize_t)backed);
			}
			printf("admit %s offset=%#zx size=%zu\n", argv[i], offset, size);
			uint64_t begin = measure ? ticks() : 0;
			void *code = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, offset);
			uint64_t elapsed = measure ? ticks() - begin : 0;
			CHECK(code != MAP_FAILED);
			if (measure) {
				size_t changed = 0, pages = 0;
				for (size_t page = 0; page < size; page += 4096) {
					size_t before = changed;
					for (size_t byte = page; byte < page + 4096; byte++)
						changed += ((unsigned char *)code)[byte] != original[byte];
					pages += changed != before;
				}
				printf("REWRITE_MAPPING file=%s pages=%zu changed_pages=%zu changed_bytes=%zu anonymous_kb=%lu mmap_ticks=%" PRIu64 " warmed_file=1\n",
				       argv[i], size / 4096, pages, changed, anonymous_kb(code), elapsed);
				free(original);
			}
			/* Withdraw and republish, exercising original-byte restoration. */
			CHECK(!mprotect(code, size, PROT_READ));
			CHECK(!mprotect(code, size, PROT_READ | PROT_EXEC));
			CHECK(!munmap(code, size));
			segments++;
		}
		CHECK(!close(fd));
	}
	CHECK(segments >= (unsigned int)(argc - 1));
	printf("rewrite-libraries passed: files=%d segments=%u\n", argc - 1, segments);
	return 0;
}
