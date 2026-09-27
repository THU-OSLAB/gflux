#!/usr/bin/env python3
"""Compile production fork-admission/store helpers on the remote build host."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
header = (root / "gflux-r3/arch/gflux/include/asm/pgtable-mmu.h").read_text()
source = (root / "gflux-r3/arch/gflux/mm/mmu.c").read_text()
start = source.index("static bool fork_pte_matches(")
predicate = source[start:source.index("\nstatic struct mm_struct *fork_source", start)]
start = header.index("static inline void __set_pte(")
publication = header[start:header.index("\n#define __HAVE_ARCH_PTEP_GET_AND_CLEAR", start)]
definitions = "\n".join(re.findall(r"^#define (?:_PAGE_\w+|GFLUX_PFN_MASK)\b[^\n]*",
                                   header.split("/* PFN shift")[0], re.M))
prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
typedef struct { unsigned long pte; } pte_t;
#define pte_val(x) ((x).pte)
#define READ_ONCE(x) (x)
static unsigned int stores, rmws;
static bool inject_ad;
#define WRITE_ONCE(slot, value) do { (slot) = (value); stores++; } while (0)
static bool try_cmpxchg(unsigned long *slot, unsigned long *old, unsigned long next);
'''
harness = r'''
static bool try_cmpxchg(unsigned long *slot, unsigned long *old, unsigned long next)
{
    rmws++;
    if (inject_ad) { *slot |= _PAGE_ACCESSED | _PAGE_DIRTY; inject_ad = false; }
    if (*slot != *old) { *old = *slot; return false; }
    *slot = next;
    return true;
}
int main(void)
{
    unsigned long required = _PAGE_PRESENT | _PAGE_USER | _PAGE_APP_KEY;
    unsigned long ad = _PAGE_ACCESSED | _PAGE_DIRTY;
    for (unsigned int executable = 0; executable < 2; executable++) {
        pte_t parent = {0x12345000 | required | (executable ? _PAGE_EXEC : _PAGE_NX)};
        assert(fork_pte_matches(parent, parent));
        for (unsigned int bit = 0; bit < 64; bit++) {
            pte_t child = {parent.pte ^ (1UL << bit)};
            assert(fork_pte_matches(parent, child) == !!((1UL << bit) & ad));
        }
        unsigned long forbidden[] = {_PAGE_RW, _PAGE_PWT, _PAGE_PCD, _PAGE_PSE,
            _PAGE_XOL, _PAGE_UFFD_WP, _PAGE_PROTNONE, _PAGE_SHARED_KEY};
        for (unsigned int i = 0; i < sizeof(forbidden)/sizeof(*forbidden); i++) {
            pte_t special = {parent.pte | forbidden[i]};
            assert(!fork_pte_matches(special, special));
        }
    }
    pte_t slot = {0}, value = {0x12345000 | required | _PAGE_NX};
    __set_pte(&slot, value);
    assert(slot.pte == value.pte && stores == 1 && rmws == 0);
    slot.pte |= ad;
    __set_pte(&slot, value);
    assert(slot.pte == (value.pte | ad) && stores == 1 && rmws == 1);
    slot = value; inject_ad = true;
    __set_pte(&slot, value);
    assert(slot.pte == (value.pte | ad) && rmws == 3);
    value.pte += 4096;
    __set_pte(&slot, value);
    assert(slot.pte == value.pte && !(slot.pte & ad));
    slot.pte = 0x12340000; /* Non-present swap encoding is not hardware-owned. */
    unsigned int before = rmws;
    __set_pte(&slot, value);
    assert(slot.pte == value.pte && stores == 2 && rmws == before);
    puts("fork PTE helpers passed: admission_matrix=128 special_fallback=1 empty_store=1 present_ad_retry=1");
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-fork-pte.") as directory:
    path = Path(directory)
    (path / "test.c").write_text(prelude + definitions + "\n" + predicate + publication + harness)
    subprocess.run([args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
