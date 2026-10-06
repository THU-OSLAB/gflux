#!/usr/bin/env python3
"""Exercise Linux seccomp and ptrace work across native syscall entry methods."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile

CASES = ("seccomp-errno", "seccomp-trap", "seccomp-kill", "seccomp-tsync", "seccomp-args", "trace-events-libc", "trace-events-raw",
         "restart-libc", "restart-raw", "seccomp-restart-libc", "seccomp-restart-raw",
         "restart-block-libc", "restart-block-raw",
         "trace-libc", "trace-raw", "sysemu-libc", "sysemu-raw")


def digest(path):
    with open(path, "rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("env", "image", "rootfs", "virtiofsd"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--case", choices=CASES, action="append")
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("run the complete VM harness as root")
    for name in ("env", "image", "rootfs", "virtiofsd"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    output = Path(tempfile.mkdtemp(prefix="gflux-syscall-work."))
    metadata = {name: {"path": str(getattr(args, name)), "sha256": digest(getattr(args, name))}
                for name in ("env", "image", "virtiofsd")}
    metadata["fixture_sha256"] = digest(args.rootfs / "bin/syscall-work")
    metadata["harness_sha256"] = digest(__file__)
    metadata["cases"] = args.case or CASES
    metadata["host_cpus"] = [2, 3, 4, 5]
    metadata["backend_cpu"] = 0
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    print(f"Evidence directory: {output}", flush=True)
    failures = []
    for mode in args.case or CASES:
        directory = output / mode
        directory.mkdir()
        config = {
            "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
            "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                        "args": ["/bin/syscall-work", mode], "env": ["PATH=/bin:/usr/bin"],
                        "cwd": "/", "noNewPrivileges": True},
            "mounts": [{"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                       {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
            "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
        }
        (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
        command = [str(args.env), "run-bundle", "--name", f"gflux-syscall-{os.getpid()}-{mode}",
                   "--image", str(args.image), "--bundle", str(directory), "--console-log", str(directory / "boot.log"),
                   "--backend-cpu", "0", "--cpus", "4", "--memory", "256M", "--accel", "kvm",
                   "--host-cpus", "2,3,4,5", "--virtiofsd", str(args.virtiofsd)]
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, start_new_session=True)
        timed_out = False
        try:
            stdout, stderr = process.communicate(timeout=45)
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
        passed = not timed_out and process.returncode == 0 and stdout == f"syscall-work {mode} passed\n".encode() and not stderr
        (directory / "result.json").write_text(json.dumps({"exit": process.returncode,
            "timed_out": timed_out, "passed": passed}) + "\n")
        print(f"{mode}: {'PASS' if passed else 'FAIL'} exit={process.returncode}", flush=True)
        if not passed:
            failures.append(mode)
    raise SystemExit(bool(failures))


if __name__ == "__main__":
    main()
