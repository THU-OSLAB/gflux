#!/usr/bin/env python3
"""Resolve the single guest source tree and its host patch directories."""
import argparse
from pathlib import Path
import re
import shlex

ROOT = Path(__file__).resolve().parent.parent


class Layout:
    def __init__(self, root=ROOT):
        self.root = Path(root)
        self.source = self.root / "guest/linux"
        self.arch = self.root / "guest/arch/gflux"
        self.patches = self.root / "guest/patches"

    def patch_dir(self, host):
        if host not in ("linux", "uos"):
            raise ValueError("patch directory must be linux or uos")
        return self.patches / host

    def validate_source(self):
        text = (self.source / "Makefile").read_text()
        major = re.search(r"^VERSION\s*=\s*(\d+)\s*$", text, re.M)
        minor = re.search(r"^PATCHLEVEL\s*=\s*(\d+)\s*$", text, re.M)
        if not major or not minor or (major[1], minor[1]) != ("7", "2"):
            raise ValueError("guest/linux is not the pinned Linux 7.2 source tree")
        if (self.source / "arch/gflux").resolve() != self.arch.resolve():
            raise ValueError("guest/linux must use the shared arch/gflux")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--source", action="store_true")
    mode.add_argument("--arch", action="store_true")
    mode.add_argument("--patch-dir", choices=("linux", "uos"))
    mode.add_argument("--shell", action="store_true")
    args = parser.parse_args()
    try:
        layout = Layout()
        layout.validate_source()
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if args.shell:
        values = {"GFLUX_ROOT": layout.root, "GFLUX_LINUX_SOURCE": layout.source,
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
