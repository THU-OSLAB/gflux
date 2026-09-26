#!/usr/bin/env python3
"""Compile the production MPK byte scanner on the remote build host."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
source = (root / "gflux-r3/arch/gflux/kernel/rewrite.c").read_text()
start = source.index("static bool sensitive_bytes(")
predicate = source[start:source.index("\nstatic bool mov_imm32", start)]
start = source.index("static bool scan_byte(")
scanner = source[start:source.index("\nstatic int analyze_mpk_if_needed", start)]
prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
typedef uint8_t u8;
#define SENSITIVE_BYTES 3
#define EXEC_EDGE_BYTES 2
#define BUILD_BUG_ON(condition) _Static_assert(!(condition), "window size")
'''
harness = r'''
int main(void)
{
    unsigned int rejected = 0;
    for (unsigned int word = 0; word < (1U << 24); word++) {
        u8 bytes[] = {word >> 16, word >> 8, word};
        bool expected = bytes[0] == 0x0f &&
            ((bytes[1] == 0x01 && bytes[2] == 0xef) ||
             (bytes[1] == 0xae && bytes[2] >= 0xd8 && bytes[2] <= 0xdf));
        assert(gflux_exec_bytes_safe(bytes, sizeof(bytes)) == !expected);
        rejected += expected;
    }
    assert(rejected == 9);
    u8 window[SENSITIVE_BYTES] = {};
    assert(!scan_byte(window, 0x0f));
    assert(!scan_byte(window, 0x01));
    assert(scan_byte(window, 0xef)); /* Separate fragments still join. */
    assert(!scan_byte(window, 0x90));
    assert(gflux_exec_bytes_safe(NULL, 0));
    puts("exec scanner passed: exhaustive_triplets=16777216 forbidden=9 split_window=1");
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-exec-scan.") as directory:
    path = Path(directory)
    (path / "test.c").write_text(prelude + predicate + scanner + harness)
    subprocess.run([args.cc, "-std=gnu11", "-O2", "-fno-builtin", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
