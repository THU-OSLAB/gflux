#!/usr/bin/env python3
"""Keep the native R3 layout and include groups consistent (no compilation)."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1] / "gflux-r3/arch/gflux"
INCLUDE = re.compile(r'^#\s*include\s*[<"]([^>"]+)[>"]')


def group(name):
    if name.startswith("linux/"):
        return 0
    if name.startswith(("asm/", "asm-generic/")):
        return 2
    if name.startswith("uapi/"):
        return 3
    return 1  # Other subsystem headers, e.g. crypto/ and net/.


def main():
    errors = []
    for obsolete in ("include/asm/x86", "kernel/x86"):
        if (ROOT / obsolete).exists():
            errors.append(f"obsolete architecture layer: {obsolete}")
    for folder in ("kernel", "mm", "lib", "crypto", "include/asm"):
        for path in sorted((ROOT / folder).rglob("*")):
            if path.suffix not in (".c", ".h", ".S"):
                continue
            previous = None
            separated = False
            for number, line in enumerate(path.read_text().splitlines(), 1):
                match = INCLUDE.match(line)
                if match:
                    name = match[1]
                    current = group(name)
                    if "asm/x86/" in name:
                        errors.append(f"{path}:{number}: obsolete include {name}")
                    if previous is not None and (
                        current < previous or (current != previous and not separated)
                    ):
                        errors.append(f"{path}:{number}: include group order/separation")
                    previous, separated = current, False
                elif not line.strip():
                    separated = True
                else:
                    # Never reorder across a conditional, macro or dependency comment.
                    previous, separated = None, False
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    print("R3 native layout and include groups passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
