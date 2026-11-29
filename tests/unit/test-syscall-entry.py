#!/usr/bin/env python3
"""Exercise syscall diagnostics, default ENOSYS and traced skipped dispatch."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--cc', default='cc')
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
source = (root / 'kernel/arch/gflux/kernel/syscall.c').read_text()
start = source.index('static const char *syscall_name(')
helper = source[start:source.index('\n#define dbg_sys', start)]
start = source.index('static void __noreturn syscall_dispatch_work(')
dispatch = source[start:source.index('\n/**', start)]
start = source.index('void __noreturn gflux_direct_syscall(')
direct = source[start:]
prelude = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <setjmp.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
static const char *const syscall_names[] = { "sys_read", NULL, "sys_close" };
#define __noreturn __attribute__((noreturn))
#define instrumentation_begin() ((void)0)
#define instrumentation_end() ((void)0)
#define dbg_sys(...) ((void)0)
struct pt_regs {
    long ax, orig_ax, irq_vector;
    unsigned long ip, cx, r11, eflags, di, si, dx, r10, r8, r9;
};
struct task { struct { struct pt_regs *regs; } thread; } task;
#define current (&task)
static struct pt_regs task_regs;
#define task_sys_regs(t) (&task_regs)
#define syscall_get_nr(t, regs) ((int)((regs)->orig_ax))
static jmp_buf returned;
static int work_mode;
static int syscall_enter_from_user_mode_work(struct pt_regs *regs, int nr)
{
    assert(regs->ax == -ENOSYS);
    if (work_mode == 2) regs->ax = 1234; /* Ptrace/seccomp supplied result. */
    return work_mode ? -1 : nr;
}
static bool do_syscall_inst(struct pt_regs *regs, int nr)
{
    if (nr != 39) return false;
    regs->ax = 42;
    return true;
}
static long sys_ni_syscall(void) { return -ENOSYS; }
static __noreturn void syscall_return_work(struct pt_regs *regs)
{
    assert(regs == &task_regs && current->thread.regs == regs);
    assert(regs->ip == 0x400002 && regs->cx == regs->ip);
    assert(regs->r11 == 0x202 && regs->irq_vector == 1);
    longjmp(returned, 1);
}
'''
harness = r'''
int main(void)
{
    assert(!strcmp(syscall_name(0), "read"));
    assert(!strcmp(syscall_name(2), "close"));
    const long rejected[] = { LONG_MIN, INT_MIN, -1, 1, 3, INT_MAX, LONG_MAX };
    for (size_t i = 0; i < ARRAY_SIZE(rejected); i++)
        assert(!strcmp(syscall_name(rejected[i]), "unknown"));
    for (volatile size_t i = 0; i < 3; i++) {
        const long numbers[] = { -1, -2, LONG_MAX };
        struct pt_regs interrupted = { .ax = numbers[i], .ip = 0x400000, .eflags = 0x202 };
        if (!setjmp(returned)) gflux_direct_syscall(&interrupted);
        assert(task_regs.ax == -ENOSYS && task_regs.orig_ax == numbers[i]);
    }
    const long aliases[] = { 39, 0x100000027L, (long)0xffffffff00000027UL };
    for (volatile size_t i = 0; i < ARRAY_SIZE(aliases); i++) {
        for (work_mode = 0; work_mode <= 2; work_mode++) {
            struct pt_regs interrupted = { .ax = aliases[i], .ip = 0x400000, .eflags = 0x202 };
            if (!setjmp(returned)) gflux_direct_syscall(&interrupted);
            assert(task_regs.ax == (work_mode == 2 ? 1234 : work_mode == 1 ? -ENOSYS : 42));
            assert(task_regs.orig_ax == aliases[i]);
        }
    }
    puts("syscall entry passed: bounded_names=1 sparse_slot=1 default_enosys=1 traced_override=1 low32=1");
}
'''
with tempfile.TemporaryDirectory(prefix='gflux-syscall-entry.') as directory:
    path = Path(directory)
    (path / 'test.c').write_text(prelude + helper + dispatch + direct + harness)
    subprocess.run([args.cc, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    str(path / 'test.c'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)
