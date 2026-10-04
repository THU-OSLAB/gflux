#!/usr/bin/env python3
"""Verify pinned Linux bases, including files covered by maintained patches.

Build/check callers already own the patch transaction. This read-only checker
derives a patched file's base in a disposable tree without acquiring that lock
again or changing the live source.
"""
import argparse
import hashlib
import importlib.util
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SPEC = importlib.util.spec_from_file_location('linux_patches', ROOT / 'scripts/linux-patches.py')
PATCHES = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PATCHES)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, default=ROOT / 'gflux-r3')
parser.add_argument('--patch-dir', type=Path, default=ROOT / 'patches/linux')
parser.add_argument('--hashes', type=Path, default=ROOT / 'patches/linux/restored.sha256')
args = parser.parse_args()
args.source = args.source.resolve(strict=True)
series = PATCHES.Series(args.patch_dir.resolve(strict=True))
snapshot = series.snapshot(args.source)
state, alternative = series.state(snapshot)
base = snapshot if state == 'base' else alternative
failed = False
for line in args.hashes.read_text().splitlines():
    if not line.strip() or line.startswith('#'):
        continue
    expected, name = line.split(None, 1)
    prefix = args.source.name + '/'
    if not name.startswith(prefix):
        raise SystemExit(f'Checksum target must be inside {prefix}: {name}')
    relative = PATCHES.relative(name[len(prefix):])
    data = base[relative][0] if relative in base else PATCHES.read_file(
        PATCHES.target(args.source, relative))[0]
    actual = hashlib.sha256(data).hexdigest()
    if actual != expected:
        print(f'{name}: FAILED (Linux base checksum)')
        failed = True
    else:
        print(f'{name}: OK (Linux base)')
raise SystemExit(1 if failed else 0)
