/* SPDX-License-Identifier: GPL-2.0 */
/* Admit real ELF executable segments without executing optional ISA paths. */
#define _GNU_SOURCE
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { perror(#x); exit(2); } } while (0)

int main(int argc, char **argv)
{
	unsigned int segments = 0;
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
			printf("admit %s offset=%#zx size=%zu\n", argv[i], offset, size);
			void *code = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, offset);
			CHECK(code != MAP_FAILED);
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
