#!/usr/bin/env python3
"""Exercise production alias-repair lock ownership and signal-side contention."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
source = (ROOT / "kernel/arch/gflux/backends/linux/mm/mmu.c").read_text()
start = source.index("bool flux_repair_present_user_alias_atomic(")
wrappers = source[start:source.index("\nvoid flux_ensure_alias(", start)]
prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
struct mm_struct { unsigned int readers; bool writer; };
enum flux_fault_event { FLUX_FAULT_ATOMIC_GUARD };
static unsigned int attempts;
static unsigned int waits;
static unsigned int repairs;
static bool result;
static bool mmap_read_trylock(struct mm_struct *mm)
{
    attempts++;
    if (mm->writer)
        return false;
    mm->readers++;
    return true;
}
static void mmap_read_lock(struct mm_struct *mm)
{
    assert(!mm->writer && !mm->readers);
    waits++;
    mm->readers++;
}
static void mmap_read_unlock(struct mm_struct *mm)
{
    assert(mm->readers);
    mm->readers--;
}
static bool flux_alias_repair_result(bool nowait, enum flux_fault_event event)
{
    assert(nowait && event == FLUX_FAULT_ATOMIC_GUARD);
    return false;
}
static bool flux_repair_present_user_alias(struct mm_struct *mm,
                                           unsigned long addr, bool nowait,
                                           unsigned int flags)
{
    assert(mm->readers && !mm->writer && addr == 4096);
    assert(flags == (nowait ? 7U : 0U));
    repairs++;
    return result;
}
'''
exercise = r'''
int main(void)
{
    struct mm_struct mm = {0};
    mm.writer = true;
    assert(!flux_repair_present_user_alias_atomic(&mm, 4096, 7));
    assert(attempts == 1 && !waits && !repairs && !mm.readers);
    mm.writer = false;
    for (unsigned int success = 0; success < 2; success++) {
        result = success;
        assert(flux_repair_present_user_alias_atomic(&mm, 4096, 7) == result);
        assert(!mm.readers);
        assert(flux_repair_present_user_alias_blocking(&mm, 4096) == result);
        assert(!mm.readers);
        mm.readers = 1;
        unsigned int old_attempts = attempts;
        unsigned int old_waits = waits;
        assert(flux_repair_present_user_alias_locked(&mm, 4096) == result);
        assert(mm.readers == 1 && attempts == old_attempts && waits == old_waits);
        mm.readers = 0;
    }
    assert(repairs == 6 && waits == 2 && attempts == 3);
    assert(!flux_repair_present_user_alias_atomic(NULL, 4096, 7));
    assert(!flux_repair_present_user_alias_blocking(NULL, 4096));
    assert(repairs == 6 && waits == 2 && attempts == 3);
    puts("native alias locks passed: writer contention defers; failures release; locked repair never reacquires");
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-alias-lock-") as temporary:
    path = Path(temporary)
    (path / "test.c").write_text(prelude + wrappers + exercise)
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
