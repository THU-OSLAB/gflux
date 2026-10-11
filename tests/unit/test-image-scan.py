#!/usr/bin/env python3
"""Check the production image opcode prefilter against byte scanning."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
parser.add_argument("--elf", type=Path)
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
source = (root / "gflux-r3/arch/gflux/kernel/rewrite.c").read_text()
start = source.index("static size_t __init next_image_opcode(")
selector = source[start:source.index("\nstatic int __init scan_image_text(", start)]
prelude = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
typedef uint8_t u8;
typedef uint64_t u64;
#define __init
#define __ffs64(x) __builtin_ctzll(x)
static u64 get_unaligned_le64(const void *p)
{
    const struct { u64 value; } __attribute__((packed)) *word = p;
    return word->value;
}
'''
harness = r'''
static void check(const u8 *code, size_t length)
{
    size_t cursor = 0;
    for (;;) {
        size_t expected = cursor;
        while (expected < length && code[expected] != 0x0f)
            expected++;
        size_t actual = next_image_opcode(code, length, cursor);
        assert(actual == expected);
        if (actual == length)
            break;
        cursor = actual + 1;
    }
}

int main(int argc, char **argv)
{
    size_t page = sysconf(_SC_PAGESIZE);
    u8 *mapping = mmap(NULL, 3 * page, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mapping != MAP_FAILED);
    u8 *bytes = mapping + page;
    assert(!mprotect(bytes, page, PROT_READ | PROT_WRITE));
    check(NULL, 0);
    uint32_t random = 17;
    for (size_t length = 0; length <= 512; length++) {
        for (size_t i = 0; i < length; i++) {
            random = random * 1664525U + 1013904223U;
            bytes[page - length + i] = random >> 24;
        }
        check(bytes + page - length, length); /* Protected following page. */
        check(bytes, length);                /* Protected preceding page. */
    }
    for (unsigned int fill = 0; fill < 256; fill++) {
        for (size_t alignment = 0; alignment < 64; alignment++) {
            u8 *code = bytes + alignment;
            memset(code, fill, 128);
            check(code, 128);
            for (size_t position = 0; position < 128; position++) {
                u8 old = code[position];
                code[position] = 0x0f;
                check(code, 128); /* Includes adjacent 0x0e borrow cases. */
                code[position] = old;
            }
        }
    }
    for (int index = 1; index < argc; index++) {
        FILE *input = fopen(argv[index], "rb");
        assert(input && !fseek(input, 0, SEEK_END));
        long length = ftell(input);
        assert(length >= 0 && !fseek(input, 0, SEEK_SET));
        u8 *code = malloc(length ? (size_t)length : 1);
        assert(code && fread(code, 1, length, input) == (size_t)length);
        check(code, length);
        free(code);
        assert(!fclose(input));
    }
    assert(!munmap(mapping, 3 * page));
    puts("image opcode scan passed: all bytes, alignments, borrow cases, guarded tails");
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-image-scan.") as directory:
    path = Path(directory)
    (path / "test.c").write_text(prelude + selector + harness)
    subprocess.run([args.cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    segments = []
    if args.elf:
        elf = args.elf.read_bytes()
        assert elf[:6] == b"\x7fELF\x02\x01"
        offset = struct.unpack_from("<Q", elf, 32)[0]
        entry_size, entries = struct.unpack_from("<HH", elf, 54)
        for index in range(entries):
            kind, flags, position, _, _, size, _, _ = struct.unpack_from(
                "<II6Q", elf, offset + index * entry_size)
            if kind == 1 and flags & 1 and size:
                segment = path / f"text-{index}"
                segment.write_bytes(elf[position:position + size])
                segments.append(str(segment))
        assert segments
    subprocess.run([str(path / "test"), *segments], check=True)
