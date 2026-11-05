#!/usr/bin/env python3
"""Direct COW store A/B on fixed-frequency 5418Y; builds must finish first."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import shutil
import statistics
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
for name in ("env", "image", "control-image", "rootfs", "virtiofsd"):
    parser.add_argument("--" + name, required=True, type=Path)
parser.add_argument("--repetitions", type=int, default=6)
parser.add_argument("--samples", type=int, default=256)
observer = parser.add_mutually_exclusive_group()
observer.add_argument("--diagnostic", action="store_true", help="Count R0 path events; not performance timing")
observer.add_argument("--mm-probe", action="store_true", help="Observe only the faulting-store MM window; not performance timing")
args = parser.parse_args()
assert os.geteuid() == 0 and socket.gethostname().split(".")[0] == "ne5260m7-5418y"
assert 1 <= args.repetitions <= 20 and 32 <= args.samples <= 8192
for field in ("env", "image", "control_image", "rootfs", "virtiofsd"):
    setattr(args, field, getattr(args, field).resolve(strict=True))
def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()
output = Path(tempfile.mkdtemp(prefix="gflux-cow-path."))
fixture = "cow-path-mm-probe" if args.mm_probe else "cow-path-counted" if args.diagnostic else "cow-path"
metadata = {field: {"path": str(getattr(args, field)), "sha256": digest(getattr(args, field))}
            for field in ("env", "image", "control_image", "virtiofsd")}
metadata.update(fixture=digest(args.rootfs / "bin" / fixture), diagnostic=args.diagnostic,
                mm_probe=args.mm_probe,
                source=digest(Path(__file__).parent.parent / "apps/cow-path.c"),
                libc=digest(args.rootfs / "backends/linux/libc.so.6"),
                loader=digest(args.rootfs / "backends/linux/ld-linux-x86-64.so.2"),
                repetitions=args.repetitions, samples=args.samples, host_cpus=[2, 3],
                frequency_khz=2000000, statistic="serialized store interval; PFN-verified")
(output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
print(f"Evidence directory: {output}", flush=True)
shutil.copy2(args.rootfs / "bin" / fixture, output / fixture)
shutil.copy2(Path(__file__).parent.parent / "apps/cow-path.c", output / "cow-path.c")
values = {}
for repetition in range(args.repetitions):
    variants = [("control", args.control_image), ("candidate", args.image)]
    if repetition % 2:
        variants.reverse()
    for variant, image in variants:
        for mode in ("copy", "reuse"):
            for cpu in (0, 2, 3):
                for bound in ("scaling_min_freq", "scaling_max_freq"):
                    assert Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/{bound}").read_text().strip() == "2000000"
            assert Path("/sys/devices/system/cpu/intel_pstate/no_turbo").read_text().strip() == "1"
            directory = output / f"{repetition}-{variant}-{mode}"
            directory.mkdir()
            config = {"ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
                "annotations": {"org.gflux.exec-image": "immutable-root"},
                "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                    "args": ["/backends/linux/ld-linux-x86-64.so.2", "--library-path", "/backends/linux",
                             "/bin/" + fixture, mode, str(args.samples)],
                    "env": ["PATH=/bin:/usr/bin", "LD_BIND_NOW=1"], "cwd": "/", "noNewPrivileges": True},
                "mounts": [{"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                           {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
                "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]}}
            (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
            command = ["timeout", "--foreground", "90s", str(args.env), "run-bundle", "--name", f"cow-path-{os.getpid()}",
                "--image", str(image), "--bundle", str(directory), "--console-log", str(directory / "boot.log"),
                "--backend-cpu", "0", "--cpus", "2", "--host-cpus", "2,3", "--memory", "1G", "--accel", "kvm",
                "--virtiofsd", str(args.virtiofsd)]
            result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            (directory / "stdout.log").write_bytes(result.stdout)
            (directory / "stderr.log").write_bytes(result.stderr)
            match = re.search(rb"COW_PATH .*pfn_verified=(\d+) median=(\d+)", result.stdout)
            assert result.returncode == 0 and not result.stderr and match and int(match[1]) == args.samples, directory
            ticks = int(match[2])
            values.setdefault(f"{variant}-{mode}", []).append(ticks)
            print(f"{repetition} {variant} {mode}: median={ticks} ticks", flush=True)
summary = {key: {"runs_ticks": runs, "median_us": statistics.median(runs) / 2000} for key, runs in values.items()}
(output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
print(json.dumps(summary), flush=True)
