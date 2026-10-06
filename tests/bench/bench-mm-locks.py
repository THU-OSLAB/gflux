#!/usr/bin/env python3
"""Run on 5418: same-mm/different-mm scaling, optionally with R3/R0 timing spans."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def run(command, directory, mode, workers, rounds, system, probe):
    process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, start_new_session=True)
    timed_out = False
    try:
        stdout, stderr = process.communicate(timeout=60)
    except subprocess.TimeoutExpired:
        timed_out = True
        os.killpg(process.pid, signal.SIGTERM)
        try:
            stdout, stderr = process.communicate(timeout=8)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            stdout, stderr = process.communicate()
    (directory / "stdout.log").write_bytes(stdout)
    (directory / "stderr.log").write_bytes(stderr)
    passed = not timed_out and process.returncode == 0 and not stderr and b"LOCKBENCH " in stdout
    phase_calls = {}
    if passed:
        records = []
        worker_cpus = []
        for line in stdout.decode().splitlines():
            if not line.startswith(("LOCKBENCH ", "LOCKWORKER ", "MM_PHASE ")):
                continue
            fields = dict(part.split("=", 1) for part in line.split()[1:])
            if line.startswith("LOCKBENCH "):
                records.append(fields)
            elif line.startswith("LOCKWORKER "):
                worker_cpus.append(int(fields["cpu"]))
            else:
                phase = fields["phase"]
                phase_calls[phase] = phase_calls.get(phase, 0) + int(fields["calls"])
        expected_calls = 2 * workers * rounds
        first_cpu = 0 if system == "guest" else 3
        passed = (len(records) == 1 and records[0]["mode"] == mode and
                  int(records[0]["workers"]) == workers and
                  int(records[0]["calls"]) == expected_calls and
                  int(records[0]["elapsed_ticks"]) > 0 and
                  sorted(worker_cpus) == list(range(first_cpu, first_cpu + workers)))
        if probe and system == "guest":
            passed = passed and all(phase_calls.get(phase) == expected_calls for phase in
                                   ("mprotect_body", "rewrite_wait", "rewrite_held"))
            passed = passed and phase_calls.get("r0_fence_roundtrip", 0) >= expected_calls
    (directory / "result.json").write_text(json.dumps({"passed": passed, "exit": process.returncode,
                                                      "timed_out": timed_out, "phase_calls": phase_calls}) + "\n")
    if not passed:
        raise RuntimeError(f"failed run: {directory}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("env", "image", "rootfs", "virtiofsd"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--probe", action="store_true")
    parser.add_argument("--fillers", action="store_true")
    parser.add_argument("--touch-pages", type=int, choices=(0, 16, 64, 256, 1024), default=0)
    parser.add_argument("--repetitions", type=int, default=3)
    parser.add_argument("--rounds", type=int, default=8192)
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("run the VM harness as root")
    if not 1 <= args.rounds <= 65536 or not 1 <= args.repetitions <= 10:
        parser.error("invalid iteration budget")
    for name in ("env", "image", "rootfs", "virtiofsd"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    output = Path(tempfile.mkdtemp(prefix="gflux-mm-locks."))
    metadata = {name: {"path": str(getattr(args, name)), "sha256": digest(getattr(args, name))}
                for name in ("env", "image", "virtiofsd")}
    metadata.update(probe=args.probe, fillers=args.fillers, touch_pages=args.touch_pages,
                    rounds=args.rounds, repetitions=args.repetitions,
                    host_cpus=[2, 3, 4, 5], backend_cpu=0, memory="1G", frequency_khz=2000000,
                    files={name: digest(args.rootfs / name) for name in
                           ("bin/native-mm-lock-bench", "native-runtime/libc.so.6",
                            "native-runtime/ld-linux-x86-64.so.2")})
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    print(f"Evidence directory: {output}", flush=True)
    for repetition in range(args.repetitions):
        for mode in ("threads", "processes"):
            for workers in (1, 2, 3):
                for system in (("guest", "host") if repetition % 2 == 0 else ("host", "guest")):
                    for cpu in (0, 2, 3, 4, 5):
                        for bound in ("scaling_min_freq", "scaling_max_freq"):
                            path = Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/{bound}")
                            if path.read_text().strip() != "2000000":
                                raise RuntimeError("experiment frequency is not locked to 2 GHz")
                    directory = output / f"{repetition}-{mode}-{workers}-{system}"
                    directory.mkdir()
                    parameters = [mode, str(workers), str(args.rounds), *(["fillers"] if args.fillers else [])]
                    if args.touch_pages:
                        parameters.append(f"touch={args.touch_pages}")
                    if system == "host":
                        command = ["taskset", "-c", "3,4,5",
                                   str(args.rootfs / "native-runtime/ld-linux-x86-64.so.2"),
                                   "--library-path", str(args.rootfs / "native-runtime"),
                                   str(args.rootfs / "bin/native-mm-lock-bench"), *parameters]
                    else:
                        config = {
                            "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
                            "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                                        "args": ["/native-runtime/ld-linux-x86-64.so.2", "--library-path", "/native-runtime",
                                                 "/bin/native-mm-lock-bench", *parameters, *(["probe"] if args.probe else [])],
                                        "env": ["PATH=/bin:/usr/bin", "LD_BIND_NOW=1"], "cwd": "/", "noNewPrivileges": True},
                            "mounts": [{"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                                       {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
                            "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
                        }
                        (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
                        command = [str(args.env), "run-bundle", "--name", f"mm-locks-{os.getpid()}",
                                   "--image", str(args.image), "--bundle", str(directory),
                                   "--console-log", str(directory / "boot.log"), "--backend-cpu", "0",
                                   "--cpus", "4", "--memory", "1G", "--accel", "kvm", "--host-cpus", "2,3,4,5",
                                   "--virtiofsd", str(args.virtiofsd)]
                    run(command, directory, mode, workers, args.rounds, system, args.probe)
                    print(f"PASS repetition={repetition} mode={mode} workers={workers} system={system}", flush=True)


if __name__ == "__main__":
    os.environ["LD_BIND_NOW"] = "1"
    main()
