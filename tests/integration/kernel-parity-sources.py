#!/usr/bin/env python3
"""Record shared architecture, runtime and active versioned patch inputs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
OWNED = (".cargo", "Cargo.toml", "Cargo.lock", "Makefile", "rust-toolchain.toml",
         "abi", "manager", "init", "backends", "include", "kmod", "scripts",
         "kernel/arch/gflux", "tests/ltp", "tests/apps/ltp-devices.c",
         "tests/integration/run-ltp-native.py", "tests/integration/compare-ltp-kernels.py",
         "tests/integration/kernel-parity-sources.py")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--init", type=Path, required=True)
    args = parser.parse_args()
    listed = subprocess.run(["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard",
                             "--", *OWNED], cwd=ROOT, capture_output=True, check=True).stdout
    files = {}
    for name in sorted(set(listed.decode().split("\0")) - {""}):
        path = ROOT / name
        if path.is_symlink():
            files[name] = dict(link=os.readlink(path))
        elif path.is_file():
            files[name] = dict(sha256=digest(path))
    for version in ("6.6", "7.2"):
        for backend in ("linux", "monitor"):
            directory = ROOT / f"kernel/patches/{version}/{backend}"
            series = directory / "series"
            names = [name.strip() for name in series.read_text().splitlines()
                     if name.strip() and not name.lstrip().startswith("#")]
            for path in (series, *(directory / name for name in names)):
                files[str(path.relative_to(ROOT))] = dict(sha256=digest(path))
    runtime = args.runtime.resolve(strict=True)
    glibc = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT / "third-party/glibc",
                           capture_output=True, text=True, check=True).stdout.strip()
    glibc_diff = subprocess.run(["git", "diff", "--binary", "HEAD"], cwd=ROOT / "third-party/glibc",
                                capture_output=True, check=True).stdout
    compiler = subprocess.run(["gcc", "--version"], capture_output=True, text=True, check=True).stdout.splitlines()[0]
    rustc = subprocess.run(["rustc", "--version"], capture_output=True, text=True, check=True).stdout.strip()
    report = dict(schema=1, files=files, glibc_commit=glibc,
                  glibc_diff_sha256=hashlib.sha256(glibc_diff).hexdigest(), compiler=compiler, rustc=rustc, init_sha256=digest(args.init),
                  runtime={str(path.relative_to(runtime)): digest(path)
                           for path in sorted(runtime.rglob("*")) if path.is_file()},
                  baseline=json.loads((ROOT / "kernel/patches/6.6/baseline.json").read_text()),
                  upstream_7_2_sha256="f9fef3d14c0df53819026f4be74459835c2a0b0dcbf5b5bbd9ea19f0829402b3")
    args.output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")


if __name__ == "__main__":
    main()
