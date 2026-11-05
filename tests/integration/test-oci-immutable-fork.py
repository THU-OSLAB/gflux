#!/usr/bin/env python3
"""Compare original Flux AE fork with the same patched runtime and image policy off/on.

Compile the unmodified AE source on 5418Y before this harness. Never execute
the Flux runtime on the host. All VM artifacts are frozen before timing.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
for name in ("env", "image", "rootfs", "virtiofsd", "source"):
    parser.add_argument("--" + name, type=Path, required=True)
parser.add_argument("--runtime", default="/backends/linux")
parser.add_argument("--control-image", type=Path, help="Also measure an older ISO with image registration enabled")
parser.add_argument("--repetitions", type=int, default=6)
args = parser.parse_args()
assert os.geteuid() == 0 and 1 <= args.repetitions <= 20
assert args.runtime.startswith("/") and ".." not in Path(args.runtime).parts
for name in ("env", "image", "rootfs", "virtiofsd", "source"):
    setattr(args, name, getattr(args, name).resolve(strict=True))
if args.control_image:
    args.control_image = args.control_image.resolve(strict=True)

def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()

output = Path(tempfile.mkdtemp(prefix="gflux-immutable-fork."))
binary = args.rootfs / "bin/flux-ae-bench-multiproc"
runtime = args.rootfs / args.runtime.lstrip("/")
metadata = {name: {"path": str(getattr(args, name)), "sha256": digest(getattr(args, name))}
            for name in ("env", "image", "virtiofsd", "source")}
metadata.update(binary_sha256=digest(binary), libc_sha256=digest(runtime / "libc.so.6"),
                loader_sha256=digest(runtime / "ld-linux-x86-64.so.2"),
                runtime=args.runtime, rootfs=str(args.rootfs), args=["fork", "1", "2000"],
                repetitions=args.repetitions, host_cpus=[2, 3], backend_cpu=0,
                cache="immutable in both variants",
                frequency_khz=2000000, statistic="AE mean parent fork return ticks")
if args.control_image:
    metadata["control_image"] = {"path": str(args.control_image), "sha256": digest(args.control_image)}
(output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
shutil.copy2(args.source, output / "bench_multiproc.c")
shutil.copy2(binary, output / "bench_multiproc")
print(f"Evidence directory: {output}", flush=True)
variants = [("anonymous", args.image, False), ("image", args.image, True)]
if args.control_image:
    variants.append(("control-image", args.control_image, True))
samples = {name: [] for name, _, _ in variants}
for repetition in range(args.repetitions):
    for name, image, enabled in (variants if repetition % 2 == 0 else reversed(variants)):
        for cpu in (0, 2, 3):
            for bound in ("scaling_min_freq", "scaling_max_freq"):
                assert Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/{bound}").read_text().strip() == "2000000"
        assert Path("/sys/devices/system/cpu/intel_pstate/no_turbo").read_text().strip() == "1"
        directory = output / f"{repetition}-{name}"
        directory.mkdir()
        config = {
            "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
            "annotations": {"org.gflux.hostfs.root-cache": "immutable"},
            "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                        "args": [args.runtime + "/ld-linux-x86-64.so.2", "--library-path", args.runtime,
                                 "/bin/flux-ae-bench-multiproc", "fork", "1", "2000"],
                        "env": ["PATH=/bin:/usr/bin", "LD_BIND_NOW=1"], "cwd": "/", "noNewPrivileges": True},
            "mounts": [{"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                       {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
            "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
        }
        if enabled:
            config["annotations"]["org.gflux.exec-image"] = "immutable-root"
        (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
        command = ["timeout", "--foreground", "90s", str(args.env), "run-bundle", "--name", f"immutable-fork-{os.getpid()}",
                   "--image", str(image), "--bundle", str(directory), "--console-log", str(directory / "boot.log"),
                   "--backend-cpu", "0", "--cpus", "2", "--memory", "1G", "--accel", "kvm",
                   "--host-cpus", "2,3", "--virtiofsd", str(args.virtiofsd)]
        result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        (directory / "stdout.log").write_bytes(result.stdout)
        (directory / "stderr.log").write_bytes(result.stderr)
        match = re.search(rb"RESULT\tfork\t([0-9.]+)\tcycles/op", result.stdout)
        passed = result.returncode == 0 and not result.stderr and match is not None
        (directory / "result.json").write_text(json.dumps({"passed": passed, "exit": result.returncode}) + "\n")
        assert passed, directory
        ticks = float(match[1])
        samples[name].append(ticks)
        print(f"variant={name} repetition={repetition} ticks={ticks} us={ticks / 2000:.3f}", flush=True)
summary = {key: {"mean_ticks": statistics.mean(values),
           "mean_us": statistics.mean(values) / 2000, "runs": values} for key, values in samples.items()}
(output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
print(json.dumps(summary), flush=True)
