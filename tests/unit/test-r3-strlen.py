#!/usr/bin/env python3
"""Check the production word scanner against bytes and mapped-page guards."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
source = (root / "gflux-r3/arch/gflux/lib/strlen_64.S").read_text()
start = source.index("SYM_FUNC_START(strlen)")
source = source[start:source.index("EXPORT_SYMBOL(strlen)", start)]
source = source.replace("SYM_FUNC_START(strlen)", ".text\n.globl r3_strlen\n.type r3_strlen,@function\nr3_strlen:")
source = source.replace("SYM_FUNC_END(strlen)", ".size r3_strlen,.-r3_strlen")
source = re.sub(r"\bRET\b", "ret", source)
source += '\n.section .note.GNU-stack,"",@progbits\n'
harness = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
extern size_t r3_strlen(const char *s);
static size_t reference(const unsigned char *s)
{
    const volatile unsigned char *p = s;
    while (*p) p++;
    return p - s;
}
int main(void)
{
    unsigned char bytes[8192];
    for (unsigned int offset = 0; offset < 64; offset++)
        for (unsigned int length = 0; length < 4096; length++) {
            memset(bytes, 0xa5, sizeof(bytes));
            bytes[offset + length] = 0;
            assert(r3_strlen((char *)bytes + offset) == length);
        }
    for (unsigned int word = 0; word < 65536; word++) {
        memset(bytes, 1, 64);
        bytes[7] = word >> 8;
        bytes[8] = word;
        bytes[9] = 0;
        assert(r3_strlen((char *)bytes + 3) == reference(bytes + 3));
    }
    size_t page = sysconf(_SC_PAGESIZE);
    unsigned char *guard = mmap(NULL, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guard != MAP_FAILED);
    assert(!mprotect(guard + page, page, PROT_READ | PROT_WRITE));
    memset(guard + page, 0x81, page);
    guard[2 * page - 1] = 0;
    for (size_t offset = 0; offset < page; offset++)
        assert(r3_strlen((char *)guard + page + offset) == page - offset - 1);
    guard[page] = 0;
    assert(!r3_strlen((char *)guard + page));
    assert(!munmap(guard, 3 * page));
    puts("strlen passed: alignments, lengths, exhaustive byte pairs, page guards");
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-strlen.") as directory:
    path = Path(directory)
    (path / "strlen.S").write_text(source)
    (path / "test.c").write_text(harness)
    subprocess.run([args.cc, "-O2", "-fno-builtin", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), str(path / "strlen.S"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
