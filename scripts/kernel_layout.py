#!/usr/bin/env python3
"""Resolve one LibOS kernel without changing either source tree."""
import argparse
import os
from pathlib import Path
import re
import shlex

ROOT = Path(__file__).resolve().parent.parent
VERSIONS = ("6.6", "7.2")


class Layout:
    def __init__(self, root=ROOT, version=None):
        self.root = Path(root)
        self.version = version or os.environ.get("KERNEL_VERSION", "6.6")
        if self.version not in VERSIONS:
            raise ValueError("KERNEL_VERSION must be 6.6 or 7.2")
        self.source = self.root / "kernel" / ("linux-" + self.version)
        self.arch = self.root / "kernel/arch/gflux"
        self.patches = self.root / "kernel/patches" / self.version
        self.build = self.root / "build" / self.version

    def patch_dir(self, backend):
        if backend not in ("monitor", "linux"):
            raise ValueError("patch backend must be monitor or linux")
        return self.patches / backend

    def validate_source(self):
        text = (self.source / "Makefile").read_text()
        major = re.search(r"^VERSION\s*=\s*(\d+)\s*$", text, re.M)
        minor = re.search(r"^PATCHLEVEL\s*=\s*(\d+)\s*$", text, re.M)
        if not major or not minor or f"{major[1]}.{minor[1]}" != self.version:
            raise ValueError("kernel source directory and upstream version disagree")
        if (self.source / "arch/gflux").resolve() != self.arch.resolve():
            raise ValueError("kernel must use the shared arch/gflux")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--source", action="store_true")
    mode.add_argument("--arch", action="store_true")
    mode.add_argument("--patch-dir", choices=("monitor", "linux"))
    mode.add_argument("--shell", action="store_true")
    args = parser.parse_args()
    try:
        layout = Layout()
        layout.validate_source()
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if args.shell:
        values = {"KERNEL_VERSION": layout.version, "GFLUX_KERNEL_SERIES": layout.version,
                  "GFLUX_ROOT": layout.root, "GFLUX_LINUX_SOURCE": layout.source,
                  "GFLUX_ARCH_SOURCE": layout.arch, "GFLUX_KERNEL_PATCHES": layout.patches}
        for name, value in values.items():
            print(f"export {name}={shlex.quote(str(value))}")
    elif args.source:
        print(layout.source)
    elif args.arch:
        print(layout.arch)
    else:
        print(layout.patch_dir(args.patch_dir))


if __name__ == "__main__":
    main()
