#!/usr/bin/env python3
"""Compile the production protection hooks with mocks on the build host."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
source = (root / "gflux-r3/arch/gflux/include/asm/pgtable-mmu.h").read_text()
start = source.index("static inline bool gflux_pte_prot_reuses_admission(")
body = source[start:source.index("\n#define __HAVE_ARCH_PTE_SAME", start)]
constants = "\n".join(re.findall(r"^#define (?:_PAGE_\w+|GFLUX_PFN_MASK)\s+[^\n]+",
                                source[:source.index("/* PFN shift")], re.M))
prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
typedef unsigned long pte_t;
struct mm_struct { struct { bool rewrite_quarantined; } context; };
struct vm_area_struct { struct mm_struct *vm_mm; };
static struct mm_struct init_mm, user_mm;
#define TASK_SIZE 0x600000000000UL
#define READ_ONCE(x) (x)
#define pte_val(x) (x)
static unsigned int clears, checks, full, stores;
static pte_t ptep_get_and_clear(struct mm_struct *mm, unsigned long addr, pte_t *pte)
{ (void)mm; (void)addr; pte_t old = *pte; *pte = 0; clears++; return old; }
static void gflux_pt_check_mapping(struct mm_struct *mm, unsigned long addr, pte_t *pte, unsigned int nr)
{ (void)mm; (void)addr; (void)pte; assert(nr == 1); checks++; }
static void __set_pte(pte_t *ptep, pte_t pte)
{ assert(!*ptep); *ptep = pte; stores++; }
#define WRITE_ONCE(slot, value) __set_pte(&(slot), (value))
static void set_ptes(struct mm_struct *mm, unsigned long addr, pte_t *ptep, pte_t pte, unsigned int nr)
{ full++; gflux_pt_check_mapping(mm, addr, ptep, nr); __set_pte(ptep, pte); }
'''
harness = r'''
static void commit(struct vm_area_struct *vma, unsigned long addr, pte_t old, pte_t next, bool fast)
{
    pte_t slot = old;
    clears = checks = full = stores = 0;
    assert(ptep_modify_prot_start(vma, addr, &slot) == old);
    assert(clears == 1 && !slot);
    ptep_modify_prot_commit(vma, addr, &slot, old, next);
    assert(checks == 1 && stores == 1 && full == !fast && slot == next);
}
int main(void)
{
    struct vm_area_struct vma = { .vm_mm = &user_mm };
    const pte_t base = 0x12345000UL | _PAGE_PRESENT | _PAGE_USER | _PAGE_NX | _PAGE_APP_KEY;
    const unsigned long mutable = _PAGE_RW | _PAGE_ACCESSED | _PAGE_DIRTY;
    const unsigned long excluded[] = { _PAGE_EXEC, _PAGE_XOL, _PAGE_PROTNONE,
        _PAGE_PSE, _PAGE_UFFD_WP, _PAGE_PCD, _PAGE_PWT };
    unsigned int cases = 0;
    for (unsigned int before = 0; before < 8; before++) {
        pte_t old = base | ((before & 1) ? _PAGE_RW : 0) |
            ((before & 2) ? _PAGE_ACCESSED : 0) | ((before & 4) ? _PAGE_DIRTY : 0);
        for (unsigned int after = 0; after < 8; after++) {
            pte_t next = base | ((after & 1) ? _PAGE_RW : 0) |
                ((after & 2) ? _PAGE_ACCESSED : 0) | ((after & 4) ? _PAGE_DIRTY : 0);
            assert(gflux_pte_prot_reuses_admission(&vma, 0x400000, old, next));
            commit(&vma, 0x400000, old, next, true);
            cases++;
        }
        for (unsigned int bit = 0; bit < 64; bit++) {
            pte_t next = old ^ (1UL << bit);
            bool fast = !!(mutable & (1UL << bit));
            assert(gflux_pte_prot_reuses_admission(&vma, 0x400000, old, next) == fast);
            commit(&vma, 0x400000, old, next, fast);
            cases++;
        }
    }
    for (unsigned int i = 0; i < sizeof(excluded) / sizeof(*excluded); i++) {
        pte_t old = base | excluded[i];
        assert(!gflux_pte_prot_reuses_admission(&vma, 0x400000, old, old | _PAGE_RW));
        commit(&vma, 0x400000, old, old | _PAGE_RW, false);
    }
    for (unsigned int key = 0; key < 16; key++) {
        pte_t old = (base & ~_PAGE_PKEY_MASK) | ((unsigned long)key << 59);
        commit(&vma, 0x400000, old, old | _PAGE_RW, key == 1);
    }
    user_mm.context.rewrite_quarantined = true;
    commit(&vma, 0x400000, base, base | _PAGE_RW, false);
    user_mm.context.rewrite_quarantined = false;
    commit(&vma, TASK_SIZE, base, base | _PAGE_RW, false);
    vma.vm_mm = &init_mm;
    commit(&vma, 0x400000, base, base | _PAGE_RW, false);
    printf("PTE protection passed: bit_matrix=%u special_fallback=1 old_snapshot=1 one_store=1\n", cases);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-pte-protection.") as directory:
    path = Path(directory)
    (path / "test.c").write_text(prelude + constants + "\n" + body + harness)
    subprocess.run([args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
