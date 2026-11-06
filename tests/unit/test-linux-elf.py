#!/usr/bin/env python3
"""Check ELF refresh using two already-built fixtures; never invokes a compiler."""
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[2]
fixtures = [Path(arg).resolve() for arg in sys.argv[1:]]
if len(fixtures) != 2:
    raise SystemExit("usage: test-r3-elf.py FIRST_ELF SECOND_ELF")
with tempfile.TemporaryDirectory(prefix="gflux-elf-refresh-") as directory:
    output = Path(directory)
    previous = None
    for fixture in fixtures:
        subprocess.run([
            "make", "-s", "-f", str(root / "tests/unit/fixtures/elf-refresh.mk"),
            "srctree=" + str(root / "kernel/linux-6.6"), "VERSION=6", "PATCHLEVEL=6", "KERNEL_VERSION=6.6", "FIXTURE=" + str(fixture),
        ], cwd=output, check=True)
        expected = output / "expected.elf"
        subprocess.run(["objcopy", "--strip-debug", str(fixture), str(expected)],
                       check=True)
        wanted = expected.read_bytes()
        if previous is not None and wanted == previous:
            raise SystemExit("fixtures must produce different stripped ELFs")
        if (output / "gflux.elf").read_bytes() != wanted:
            raise SystemExit("stale gflux.elf after PHONY vmlinux changed")
        previous = wanted
print("R3 ELF refresh passed: PHONY prerequisite cannot retain a stale image")
