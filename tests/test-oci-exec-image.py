#!/usr/bin/env python3
"""Run immutable-image correctness or fork/child-work controls on 5418."""
import argparse
import hashlib
import json
import os
import shutil
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
for name in ("env", "image", "rootfs", "virtiofsd"):
    parser.add_argument("--" + name, type=Path, required=True)
parser.add_argument("--expected-image", type=int, choices=(0, 1), default=1)
parser.add_argument("--case", choices=("basic", "mutable", "closed-source", "unsafe", "uffd-minor", "fail-nth", "bench"), action="append")
parser.add_argument("--pages", type=int, default=512)
parser.add_argument("--child-pages", type=int, default=1)
parser.add_argument("--repetitions", type=int, default=1)
parser.add_argument("--cpus", type=int, choices=(2, 4), default=4)
args = parser.parse_args()
assert os.geteuid() == 0 and 1 <= args.repetitions <= 10
assert 1 <= args.pages <= 1024 and 0 <= args.child_pages <= args.pages
for name in ("env", "image", "rootfs", "virtiofsd"):
    setattr(args, name, getattr(args, name).resolve(strict=True))
def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()
output = Path(tempfile.mkdtemp(prefix="gflux-exec-image."))
cases = args.case or (["basic", "mutable", "closed-source", "unsafe", "uffd-minor"] if args.expected_image
                      else ["basic", "mutable", "closed-source", "unsafe"])
metadata = {name: {"path": str(getattr(args, name)), "sha256": digest(getattr(args, name))}
            for name in ("env", "image", "virtiofsd")}
metadata.update(fixture_sha256=digest(args.rootfs / "bin/exec-image"),
                expected_image=args.expected_image, cases=cases, repetitions=args.repetitions,
                pages=args.pages, child_pages=args.child_pages, cpus=args.cpus)
(output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
# Preserve the exact diagnostic ELF when subsequent test additions rebuild it.
shutil.copy2(args.rootfs / "bin/exec-image", output / "exec-image")
shutil.copy2(Path(__file__).parent / "apps/exec-image.c", output / "exec-image.c")
print(f"Evidence directory: {output}", flush=True)
failures = []
for repetition in range(args.repetitions):
    for case in cases:
        directory = output / f"{repetition}-{case}"
        directory.mkdir()
        parameters = [case, str(args.expected_image)]
        if case == "bench":
            parameters += [str(args.pages), str(args.child_pages)]
            for cpu in [0, *range(2, 2 + args.cpus)]:
                for bound in ("scaling_min_freq", "scaling_max_freq"):
                    assert Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/{bound}").read_text().strip() == "2000000"
        config = {
            "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
            "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                        "args": ["/native-runtime/ld-linux-x86-64.so.2", "--library-path", "/native-runtime",
                                 "/bin/exec-image", *parameters],
                        "env": ["PATH=/bin:/usr/bin", "LD_BIND_NOW=1"], "cwd": "/", "noNewPrivileges": True},
            "mounts": [{"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                       {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
            "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
        }
        (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
        command = ["timeout", "--foreground", "90s", str(args.env), "run-bundle", "--name", f"exec-image-{os.getpid()}-{case}",
                   "--image", str(args.image), "--bundle", str(directory), "--console-log", str(directory / "boot.log"),
                   "--backend-cpu", "0", "--cpus", str(args.cpus), "--memory", "1G", "--accel", "kvm",
                   "--host-cpus", ",".join(str(cpu) for cpu in range(2, 2 + args.cpus)), "--virtiofsd", str(args.virtiofsd)]
        result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        (directory / "stdout.log").write_bytes(result.stdout)
        (directory / "stderr.log").write_bytes(result.stderr)
        marker = b"IMAGE_BENCH " if case == "bench" else f"IMAGE_TEST {case} passed:".encode()
        passed = result.returncode == 0 and not result.stderr and marker in result.stdout
        (directory / "result.json").write_text(json.dumps({"passed": passed, "exit": result.returncode}) + "\n")
        print(f"{case} repetition={repetition}: {'PASS' if passed else 'FAIL'}", flush=True)
        if not passed:
            failures.append(str(directory))
raise SystemExit(bool(failures))
