#!/usr/bin/env python3
"""Build a stock-Linux fork/COW control on 5418Y (no host kernel changes)."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
for name in ("output", "kernel", "native-runtime", "benchmark"):
    parser.add_argument("--" + name, type=Path, required=True)
parser.add_argument("--diagnostic", type=Path)
parser.add_argument("--cow-benchmark", type=Path)
parser.add_argument("--kernel-release", help="Record the expected release of a separately built guest")
parser.add_argument("--kernel-config", type=Path, help="Archive the guest build configuration")
args = parser.parse_args()
assert socket.gethostname().split(".")[0] == "ne5260m7-5418y", "compile only on 5418Y"
args.output.mkdir(parents=True, exist_ok=True)
output = args.output.resolve()
assert output not in (Path("/"), Path.home())

def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()

with tempfile.TemporaryDirectory(prefix="root.", dir=output) as temporary:
    root = Path(temporary)
    for name in ("bin", "runtime", "proc", "sys", "dev"):
        (root / name).mkdir()
    subprocess.run(["cc", "-static", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(Path(__file__).parent.parent / "apps/fork-linux-init.c"), "-o", str(root / "init")], check=True)
    shutil.copy2(args.benchmark, root / "bin/flux-ae-bench-multiproc")
    if args.diagnostic:
        shutil.copy2(args.diagnostic, root / "bin/fork-diagnostic")
    if args.cow_benchmark:
        shutil.copy2(args.cow_benchmark, root / "bin/cow-path")
    for name in ("ld-linux-x86-64.so.2", "libc.so.6"):
        shutil.copy2(args.native_runtime / name, root / "runtime" / name)
    members = [".", *sorted(str(path.relative_to(root)) for path in root.rglob("*"))]
    archive = subprocess.run(["cpio", "--quiet", "-o", "-H", "newc"],
                             input=("\n".join(members) + "\n").encode(), cwd=root,
                             stdout=subprocess.PIPE, check=True).stdout
    with (output / "initramfs.cpio.gz").open("wb") as stream:
        stream.write(gzip.compress(archive, mtime=0))
    shutil.copy2(root / "init", output / "init")
shutil.copy2(args.kernel, output / "vmlinuz")
metadata = {"kernel_source": str(args.kernel), "kernel_sha256": digest(output / "vmlinuz"),
            "initrd_sha256": digest(output / "initramfs.cpio.gz"),
            "init_sha256": digest(output / "init"), "benchmark_sha256": digest(args.benchmark),
            "libc_sha256": digest(args.native_runtime / "libc.so.6"),
            "loader_sha256": digest(args.native_runtime / "ld-linux-x86-64.so.2")}
if args.diagnostic:
    metadata["diagnostic_sha256"] = digest(args.diagnostic)
if args.cow_benchmark:
    metadata["cow_sha256"] = digest(args.cow_benchmark)
if args.kernel_release:
    metadata["kernel_release"] = args.kernel_release
if args.kernel_config:
    shutil.copy2(args.kernel_config, output / "kernel.config")
    metadata["kernel_config_sha256"] = digest(output / "kernel.config")
(output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
print(output)
