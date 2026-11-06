#!/usr/bin/env python3
"""Keep CALL/JMP IRQ state while adapting the real 7.2 syscall exit wrapper."""
import argparse
import importlib.util
import re
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


def effective_header(name):
    source = ROOT / "kernel/linux-7.2"
    spec = importlib.util.spec_from_file_location("patches", ROOT / "scripts/linux-patches.py")
    patches = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(patches)
    catalog = patches.Series(ROOT / "kernel/patches/7.2/linux")
    # Reconstruct only this header, so another version/profile can build in parallel.
    with tempfile.TemporaryDirectory(prefix="gflux-entry-catalog-") as temporary:
        directory = Path(temporary)
        names = []
        for index, (_, blob) in enumerate(catalog.patches):
            sections = re.split(r"(?=^--- a/)", blob.decode(), flags=re.MULTILINE)
            selected = [section for section in sections if section.startswith(f"--- a/{name}\n")]
            if selected:
                patch_name = f"entry-{index:03d}.patch"
                (directory / patch_name).write_text("".join(selected))
                names.append(patch_name)
        (directory / "series").write_text("\n".join(names) + "\n")
        series = patches.Series(directory)
        snapshot = series.snapshot(source)
        state, alternative = series.state(snapshot)
        return (alternative if state == "base" else snapshot)[name][0].decode()



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="cc")
    args = parser.parse_args()
    header = effective_header("include/linux/entry-common.h")
    exit_body = function(header, "static __always_inline void syscall_exit_to_user_mode(")
    native = (ROOT / "kernel/arch/gflux/arch/x86/include/asm/x86/entry-common.h").read_text()
    native_helpers = function(native, "static inline void local_irq_disable_exit_to_user(")
    prelude = r'''
#include <assert.h>
#include <stdbool.h>
#ifndef __always_inline
#define __always_inline inline __attribute__((always_inline))
#endif
#define instrumentation_begin() do { } while (0)
#define instrumentation_end() do { } while (0)
struct pt_regs { int unused; };
static bool enabled;
static int stage;
static void syscall_exit_to_user_mode_work(struct pt_regs *regs)
{
    assert(stage++ == 0);
}
static void syscall_exit_to_user_mode_prepare(struct pt_regs *regs)
{
    assert(stage++ == 1);
}
static void exit_to_user_mode(void)
{
    assert(stage++ == 2);
}
'''
    harness = r'''
int main(void)
{
    struct pt_regs regs = {0};
    for (int original = 0; original <= 1; original++) {
        stage = 0;
        enabled = original;
        syscall_exit_to_user_mode(&regs);
        assert(enabled == original && stage == 3);
    }
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix="gflux-versioned-entry-") as temporary:
        directory = Path(temporary)
        (directory / "test.c").write_text(prelude + native_helpers + exit_body + harness)
        subprocess.run([args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-parameter", str(directory / "test.c"),
                        "-o", str(directory / "test")], check=True)
        subprocess.run([str(directory / "test")], check=True)
    print("7.2 syscall exit preserves CALL IRQ state and completes all exit work")


if __name__ == "__main__":
    main()
