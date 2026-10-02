#!/usr/bin/env python3
"""AE fork or direct COW: native Linux, stock Linux/KVM and gFlux on 5418Y.

Use a stock kernel matching the host, or explicitly name a separately built
guest release, with a prepared native initramfs. Pin
QEMU's vCPU before its first instruction, as the gFlux launcher does. Guest
Linux uses one vCPU; gFlux uses one Linux worker plus its required sidecar.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import statistics
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
for name in ("env", "image", "rootfs", "virtiofsd", "kernel", "initrd", "native-runtime", "source"):
    parser.add_argument("--" + name, type=Path, required=True)
parser.add_argument("--repetitions", type=int, default=6)
parser.add_argument("--diagnostic", action="store_true")
parser.add_argument("--workload", choices=("fork", "cow-copy", "cow-reuse"), default="fork")
parser.add_argument("--linux-possible-cpus", type=int, default=1)
parser.add_argument("--linux-smp-locks", action="store_true", help="Keep stock x86 SMP LOCK prefixes with noreplace-smp")
parser.add_argument("--guest-kernel-release", default=os.uname().release,
                    help="Expected stock guest release; defaults to the host release")
parser.add_argument("--gflux-runtime", default="/gflux-runtime", help="Primary: patched runtime; a native runtime is diagnostic-only")
parser.add_argument("--platform", choices=("native", "kvm", "gflux"), action="append")
args = parser.parse_args()
assert os.geteuid() == 0 and 1 <= args.repetitions <= 12
assert not args.diagnostic or args.workload == "fork"
assert 1 <= args.linux_possible_cpus <= 24
assert args.gflux_runtime.startswith("/") and ".." not in Path(args.gflux_runtime).parts
assert socket.gethostname().split(".")[0] == "ne5260m7-5418y"
for field in ("env", "image", "rootfs", "virtiofsd", "kernel", "initrd", "native_runtime", "source"):
    setattr(args, field, getattr(args, field).resolve(strict=True))
cow_mode = args.workload.removeprefix("cow-") if args.workload.startswith("cow-") else None
binary_name = "cow-path" if cow_mode else "fork-diagnostic" if args.diagnostic else "flux-ae-bench-multiproc"
benchmark_args = [cow_mode, "256"] if cow_mode else ["fork", "1", "2000"]
output = Path(tempfile.mkdtemp(prefix="fork-platforms."))

def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()

metadata = {field: {"path": str(getattr(args, field)), "sha256": digest(getattr(args, field))}
            for field in ("env", "image", "virtiofsd", "kernel", "initrd", "source")}
metadata.update(binary_sha256=digest(args.rootfs / "bin" / binary_name),
                native_libc=digest(args.native_runtime / "libc.so.6"),
                gflux_libc=digest(args.rootfs / args.gflux_runtime.lstrip("/") / "libc.so.6"),
                gflux_runtime=args.gflux_runtime,
                host_kernel=os.uname().release, repetitions=args.repetitions,
                guest_kernel_release=args.guest_kernel_release,
                workload=args.workload, statistic="median store ticks" if cow_mode else "mean fork ticks",
                diagnostic=args.diagnostic, host_worker_cpu=3, backend_cpu=0,
                gflux_sidecar_cpu=2, frequency_khz=2000000,
                linux_backing="native: host filesystem; KVM: initramfs", rootfs=str(args.rootfs))
metadata["linux_possible_cpus"] = args.linux_possible_cpus
metadata["linux_smp_locks"] = args.linux_smp_locks
control_metadata = json.loads((args.initrd.parent / "metadata.json").read_text())
assert control_metadata["initrd_sha256"] == metadata["initrd"]["sha256"]
assert control_metadata["kernel_sha256"] == metadata["kernel"]["sha256"]
assert control_metadata["cow_sha256" if cow_mode else "diagnostic_sha256" if args.diagnostic else "benchmark_sha256"] == metadata["binary_sha256"]
assert control_metadata["libc_sha256"] == metadata["native_libc"]
if "kernel_release" in control_metadata:
    assert control_metadata["kernel_release"] == args.guest_kernel_release
metadata["harness_sha256"] = digest(Path(__file__))
(output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
shutil.copy2(args.source, output / "benchmark-source.c")
shutil.copy2(args.rootfs / "bin" / binary_name, output / binary_name)
print(f"Evidence directory: {output}", flush=True)

def stock_linux(directory):
    qmp = directory / "qmp.sock"
    log = directory / "serial.log"
    command = ["taskset", "-c", "0", "qemu-system-x86_64", "-machine", "q35,accel=kvm",
               "-cpu", "host", "-smp", f"1,maxcpus={args.linux_possible_cpus}", "-m", "1G", "-display", "none", "-monitor", "none",
               "-serial", f"file:{log}", "-no-reboot", "-nic", "none", "-kernel", str(args.kernel),
               "-initrd", str(args.initrd), "-append", "console=ttyS0 quiet rdinit=/init panic=-1" +
               (" noreplace-smp" if args.linux_smp_locks else "") +
               (" fork.diagnostic=1" if args.diagnostic else "") +
               (f" cow.mode={cow_mode}" if cow_mode else ""),
               "-S", "-qmp", f"unix:{qmp},server=on,wait=off"]
    (directory / "command.json").write_text(json.dumps(command) + "\n")
    with (directory / "qemu.stderr").open("wb") as errors:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=errors)
        try:
            deadline = time.monotonic() + 15
            while not qmp.exists():
                assert process.poll() is None and time.monotonic() < deadline
                time.sleep(0.02)
            with socket.socket(socket.AF_UNIX) as connection:
                connection.settimeout(15)
                connection.connect(str(qmp))
                stream = connection.makefile("rwb", buffering=0)
                assert "QMP" in json.loads(stream.readline())
                def request(name):
                    stream.write(json.dumps({"execute": name}).encode() + b"\n")
                    while True:
                        response = json.loads(stream.readline())
                        if "error" in response: raise RuntimeError(response)
                        if "return" in response: return response["return"]
                request("qmp_capabilities")
                cpus = request("query-cpus-fast")
                assert len(cpus) == 1
                os.sched_setaffinity(cpus[0]["thread-id"], {3})
                assert os.sched_getaffinity(cpus[0]["thread-id"]) == {3}
                (directory / "vcpu.json").write_text(json.dumps(cpus) + "\n")
                request("cont")
            result = process.wait(timeout=120)
            data = log.read_bytes()
            assert result == 0 and b"LINUX_CONTROL exit=0" in data
            assert f"LINUX_CONTROL release={args.guest_kernel_release} online=1".encode() in data
            possible = "0" if args.linux_possible_cpus == 1 else f"0-{args.linux_possible_cpus - 1}"
            assert f"LINUX_POSSIBLE {possible}\r\n".encode() in data or f"LINUX_POSSIBLE {possible}\n".encode() in data
            return data
        finally:
            if process.poll() is None:
                process.terminate()
                try: process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    process.kill(); process.wait()

samples = {}
platforms = args.platform or ["native", "kvm", "gflux"]
for repetition in range(args.repetitions):
    for platform in (platforms if repetition % 2 == 0 else list(reversed(platforms))):
        for cpu in (0, 2, 3):
            for limit in ("scaling_min_freq", "scaling_max_freq"):
                assert Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/{limit}").read_text().strip() == "2000000"
        assert Path("/sys/devices/system/cpu/intel_pstate/no_turbo").read_text().strip() == "1"
        directory = output / f"{repetition}-{platform}"
        directory.mkdir()
        if platform == "kvm":
            data = stock_linux(directory)
        else:
            if platform == "native":
                command = ["taskset", "-c", "3", str(args.native_runtime / "ld-linux-x86-64.so.2"),
                           "--library-path", str(args.native_runtime),
                           str(args.rootfs / "bin" / binary_name), *benchmark_args]
            else:
                config = {"ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
                    "annotations": {"org.gflux.exec-image": "immutable-root"},
                    "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                        "args": [args.gflux_runtime + "/ld-linux-x86-64.so.2", "--library-path", args.gflux_runtime,
                                 "/bin/" + binary_name, *benchmark_args],
                        "env": ["PATH=/bin:/usr/bin", "LD_BIND_NOW=1"], "cwd": "/", "noNewPrivileges": True},
                    "mounts": [{"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                               {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
                    "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]}}
                (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
                command = [str(args.env), "run-bundle", "--name", f"fork-platforms-{os.getpid()}",
                           "--image", str(args.image), "--bundle", str(directory), "--console-log", str(directory / "boot.log"),
                           "--backend-cpu", "0", "--cpus", "2", "--memory", "1G", "--accel", "kvm",
                           "--host-cpus", "2,3", "--virtiofsd", str(args.virtiofsd)]
            (directory / "command.json").write_text(json.dumps(command) + "\n")
            result = subprocess.run(["timeout", "--foreground", "120s", *command], stdin=subprocess.DEVNULL,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd="/",
                                    env={"PATH": "/usr/local/bin:/usr/bin:/bin", "LD_BIND_NOW": "1", "TMPDIR": str(output.parent)})
            (directory / "stderr.log").write_bytes(result.stderr)
            assert result.returncode == 0 and not result.stderr, (platform, result.returncode, result.stderr)
            data = result.stdout
        (directory / "stdout.log").write_bytes(data)
        if args.diagnostic:
            assert b"FORK_DIAGNOSTIC " in data
            print(f"{platform} repetition={repetition}: diagnostic PASS", flush=True)
        else:
            if cow_mode:
                match = re.search(rb"COW_PATH mode=" + cow_mode.encode() +
                                  rb" samples=256 pfn_verified=256 median=(\d+)", data)
            else:
                match = re.search(rb"RESULT\tfork\t([0-9.]+)\tcycles/op", data)
            assert match, data[-2000:]
            ticks = float(match[1])
            samples.setdefault(platform, []).append(ticks)
            print(f"{platform} repetition={repetition} ticks={ticks} us={ticks / 2000:.3f}", flush=True)
summary = {name: {"runs_ticks": values,
                  "mean_run_median_us" if cow_mode else "mean_us": statistics.mean(values) / 2000,
                  "median_run_median_us" if cow_mode else "median_run_mean_us": statistics.median(values) / 2000}
           for name, values in samples.items()}
(output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
print(json.dumps(summary), flush=True)
