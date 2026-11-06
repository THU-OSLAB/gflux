#!/usr/bin/env python3
"""Exercise production migration handoff with changed PTEs, folios and bytes."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
header = (root / "kernel/arch/gflux/include/asm/pgtable-mmu.h").read_text()
source = (root / "kernel/arch/gflux/mm/mmu.c").read_text()
start = source.index("static bool migration_exec_pte(")
helpers = source[start:source.index("\nvoid gflux_restore_migration_pte", start)]
definitions = "\n".join(re.findall(r"^#define (?:_PAGE_\w+|GFLUX_PFN_MASK)\b[^\n]*",
                                   header.split("/* PFN shift")[0], re.M))
prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define PAGE_SIZE 4096
#define VM_EXEC 1
#define VM_WRITE 2
#define VM_SHARED 4
#define CONFIG_GFLUX_MPK 1
#define IS_ENABLED(x) (x)
#define READ_ONCE(x) (x)
typedef struct { unsigned long pte; } pte_t;
typedef struct { unsigned long val; } swp_entry_t;
struct mm_struct { struct { bool rewrite_quarantined; } context; } init_mm;
struct vm_area_struct { struct mm_struct *vm_mm; unsigned long vm_flags; };
struct folio { unsigned long pfn; bool locked, anon, large, device; char data[PAGE_SIZE]; };
#define pte_val(x) ((x).pte)
#define __pte(x) ((pte_t){x})
#define pte_present(x) (!!(pte_val(x) & _PAGE_PRESENT))
#define pte_pfn(x) ((pte_val(x) & GFLUX_PFN_MASK) >> 12)
#define pte_swp_uffd_wp(x) (!!(pte_val(x) & _PAGE_SWP_UFFD_WP))
#define folio_test_locked(x) ((x)->locked)
#define folio_test_anon(x) ((x)->anon)
#define folio_test_large(x) ((x)->large)
#define folio_is_zone_device(x) ((x)->device)
#define folio_pfn(x) ((x)->pfn)
#define folio_address(x) ((x)->data)
static swp_entry_t pte_to_swp_entry(pte_t pte) { return (swp_entry_t){pte.pte}; }
static bool is_migration_entry(swp_entry_t e) { return ((e.val >> 1) & 31) >= 29; }
static bool is_writable_migration_entry(swp_entry_t e) { return ((e.val >> 1) & 31) == 31; }
static unsigned long swp_offset_pfn(swp_entry_t e) { return (e.val >> 12) & 0xffffffffUL; }
'''
harness = r'''
int main(void)
{
    struct mm_struct mm = {0};
    struct vm_area_struct vma = {&mm, VM_EXEC};
    struct folio src = {.pfn=0x12345, .locked=true, .anon=true};
    struct folio dst = {.pfn=0x23456, .locked=true, .anon=true};
    unsigned long required = _PAGE_PRESENT | _PAGE_USER | _PAGE_APP_KEY | _PAGE_EXEC;
    pte_t prior = __pte((src.pfn << 12) | required);
    pte_t next = __pte((dst.pfn << 12) | required);
    pte_t entry = __pte((src.pfn << 12) | (29UL << 1));
    for (unsigned int type=29; type<=30; type++) {
        entry = __pte((src.pfn << 12) | (type << 1));
        pte_t token = gflux_migration_entry(&vma, &src, prior, entry);
        assert(token.pte == (entry.pte | _PAGE_SWP_EXEC_ADMITTED));
        assert(migration_exec_admitted(&vma, token, next, &src, &dst));
        assert(migration_exec_admitted(&vma, token, prior, &src, &src));
        for (unsigned int bit=0; bit<64; bit++) {
            pte_t mutated = __pte(next.pte ^ (1UL << bit));
            assert(migration_exec_admitted(&vma, token, mutated, &src, &dst) ==
                   !!((1UL << bit) & (_PAGE_ACCESSED | _PAGE_DIRTY)));
        }
        for (unsigned int i=0; i<PAGE_SIZE; i++) {
            dst.data[i]=1;
            assert(!migration_exec_admitted(&vma, token, next, &src, &dst));
            dst.data[i]=0;
        }
        assert(!migration_exec_admitted(&vma, entry, next, &src, &dst));
        pte_t wrong = __pte(token.pte + PAGE_SIZE);
        assert(!migration_exec_admitted(&vma, wrong, next, &src, &dst));
        wrong = __pte(token.pte | _PAGE_SWP_UFFD_WP);
        assert(!migration_exec_admitted(&vma, wrong, next, &src, &dst));
        wrong = __pte(prior.pte | _PAGE_XOL);
        assert(gflux_migration_entry(&vma, &src, wrong, entry).pte == entry.pte);
        bool *guards[] = {&src.locked, &dst.locked, &src.anon, &dst.anon,
                          &src.large, &dst.large, &src.device, &dst.device};
        for (unsigned int i=0; i<8; i++) {
            *guards[i] = !*guards[i];
            assert(!migration_exec_admitted(&vma, token, next, &src, &dst));
            if (!(i & 1))
                assert(gflux_migration_entry(&vma, &src, prior, entry).pte == entry.pte);
            *guards[i] = !*guards[i];
        }
        for (unsigned int flags=0; flags<8; flags++) {
            vma.vm_flags=flags;
            assert(migration_exec_admitted(&vma, token, next, &src, &dst) == (flags==VM_EXEC));
            assert(!!(gflux_migration_entry(&vma, &src, prior, entry).pte &
                      _PAGE_SWP_EXEC_ADMITTED) == (flags==VM_EXEC));
        }
        vma.vm_flags=VM_EXEC;
        mm.context.rewrite_quarantined=true;
        assert(!migration_exec_admitted(&vma, token, next, &src, &dst));
        assert(gflux_migration_entry(&vma, &src, prior, entry).pte == entry.pte);
        mm.context.rewrite_quarantined=false;
        vma.vm_mm=&init_mm;
        assert(!migration_exec_admitted(&vma, token, next, &src, &dst));
        vma.vm_mm=&mm;
    }
    for (unsigned int type=0; type<32; type++) {
        entry = __pte((src.pfn << 12) | (type << 1));
        pte_t token = gflux_migration_entry(&vma, &src, prior, entry);
        bool supported = type==29 || type==30;
        assert(!!(token.pte & _PAGE_SWP_EXEC_ADMITTED) == supported);
        token.pte |= _PAGE_SWP_EXEC_ADMITTED;
        assert(migration_exec_admitted(&vma, token, next, &src, &dst) == supported);
    }
    puts("migration handoff passed: 128 PTE mutations, 8192 byte mismatches, failed migration and fallback gates");
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-migration-pte.") as directory:
    path = Path(directory)
    (path / "test.c").write_text(prelude + definitions + "\n" + (root / "kernel/arch/gflux/versions/6.6/include/asm/gflux-migration-api.h").read_text() + helpers + harness)
    subprocess.run([args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
