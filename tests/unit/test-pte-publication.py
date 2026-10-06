#!/usr/bin/env python3
"""Compile the actual PTE batch helper with admission mocks, on the build host.

Tests validation/publication ordering, not hardware A/D or concurrent MM races;
those remain covered by the in-kernel PTE, fork, COW and SMP TLB regressions.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
source = (root / "gflux-r3/arch/gflux/include/asm/pgtable-mmu.h").read_text()
start = source.index("static inline void __set_ptes(")
body = source[start:source.index("\n#define set_ptes", start)]
prelude = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
typedef unsigned long pte_t;
struct mm_struct { int unused; };
#define PAGE_SIZE 4096UL
#define READ_ONCE(x) (x)
#define __pte(x) (x)
#define pte_val(x) (x)
static jmp_buf failure;
static pte_t entries[4];
static unsigned int prepares, writes, reject, total;
static void gflux_pt_check_mapping(struct mm_struct *mm, unsigned long addr,
                                  pte_t *ptep, unsigned int nr)
{
    (void)mm;
    assert(addr == 0 && ptep == entries);
    if (!nr || nr > 4) longjmp(failure, 1);
    total = nr;
}
static pte_t gflux_prepare_pte(struct mm_struct *mm, unsigned long addr,
                              pte_t old, pte_t pte)
{
    (void)mm;
    assert(!old && pte == PAGE_SIZE + addr);
    prepares++;
    if (addr / PAGE_SIZE == reject) longjmp(failure, 1);
    return pte | 0x20;
}
static void __set_pte(pte_t *slot, pte_t pte)
{
    assert(prepares >= total); /* whole batch checked before first write */
    assert(slot == entries + writes);
    assert(pte == ((writes + 1) * PAGE_SIZE | 0x20));
    *slot = pte;
    writes++;
}
static pte_t __pte_next_pfn(pte_t pte) { return pte + PAGE_SIZE; }
'''
harness = r'''
static void run(unsigned int nr, unsigned int bad)
{
    struct mm_struct mm = {0};
    prepares = writes = total = 0;
    reject = bad;
    memset(entries, 0, sizeof(entries));
    if (!setjmp(failure)) {
        __set_ptes(&mm, 0, entries, PAGE_SIZE, nr);
        assert(nr && nr <= 4 && bad >= nr);
        assert(writes == nr && prepares == 2 * nr - 1);
    } else {
        assert(!nr || nr > 4 || bad < nr);
        assert(!writes); /* no partial publication on failed admission */
    }
}
int main(void)
{
    run(0, 4); run(5, 4);
    for (unsigned int nr = 1; nr <= 4; nr++) {
        run(nr, 4);
        for (unsigned int bad = 0; bad < nr; bad++) run(nr, bad);
    }
    puts("PTE publication passed: single_admission=1 batch_preflight=1 reject_before_store=1");
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-pte-publication.") as directory:
    path = Path(directory)
    (path / "test.c").write_text(prelude + body + harness)
    subprocess.run([args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
