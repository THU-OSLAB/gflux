#!/usr/bin/env python3
"""Check A/B syscall instruction bytes, results and MPK re-admission on 5418."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
for name in ("env", "image", "rootfs", "virtiofsd"):
    parser.add_argument("--" + name, type=Path, required=True)
parser.add_argument("--mode", choices=("a", "b"), required=True)
parser.add_argument("--repetitions", type=int, default=1)
args = parser.parse_args()
assert os.geteuid() == 0 and 1 <= args.repetitions <= 10
for name in ("env", "image", "rootfs", "virtiofsd"):
    setattr(args, name, getattr(args, name).resolve(strict=True))
output = Path(tempfile.mkdtemp(prefix="gflux-syscall-dispatch."))
def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()
metadata = {name: {"path": str(getattr(args, name)), "sha256": digest(getattr(args, name))}
            for name in ("env", "image", "virtiofsd")}
metadata.update(mode=args.mode, repetitions=args.repetitions, cpus=2,
                frequency_khz=2000000, fixture_sha256=digest(args.rootfs / "bin/syscall-dispatch"))
(output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
shutil.copy2(args.rootfs / "bin/syscall-dispatch", output / "syscall-dispatch")
shutil.copy2(Path(__file__).parent.parent / "apps/syscall-dispatch.c", output / "syscall-dispatch.c")
print(f"Evidence directory: {output}", flush=True)
for repetition in range(args.repetitions):
    for cpu in (0, 2, 3):
        for bound in ("scaling_min_freq", "scaling_max_freq"):
            assert Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/{bound}").read_text().strip() == "2000000"
    directory = output / str(repetition)
    directory.mkdir()
    config = {
        "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
        "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                    "args": ["/native-runtime/ld-linux-x86-64.so.2", "--library-path", "/native-runtime",
                             "/bin/syscall-dispatch", args.mode],
                    "env": ["PATH=/bin:/usr/bin", "LD_BIND_NOW=1"], "cwd": "/", "noNewPrivileges": True},
        "mounts": [{"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                   {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
        "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
    }
    (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
    result = subprocess.run(["timeout", "--foreground", "90s", str(args.env), "run-bundle",
        "--name", f"syscall-dispatch-{os.getpid()}-{repetition}", "--image", str(args.image),
        "--bundle", str(directory), "--console-log", str(directory / "boot.log"),
        "--backend-cpu", "0", "--cpus", "2", "--memory", "1G", "--accel", "kvm",
        "--host-cpus", "2,3", "--virtiofsd", str(args.virtiofsd)],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    (directory / "stdout.log").write_bytes(result.stdout)
    (directory / "stderr.log").write_bytes(result.stderr)
    passed = result.returncode == 0 and not result.stderr and b"syscall-dispatch passed:" in result.stdout
    (directory / "result.json").write_text(json.dumps({"exit": result.returncode, "passed": passed}) + "\n")
    print(f"mode={args.mode} repetition={repetition} passed={passed}", flush=True)
    if not passed:
        raise SystemExit(1)
