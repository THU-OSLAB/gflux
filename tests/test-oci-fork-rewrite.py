#!/usr/bin/env python3
"""Verify native fork/rewrite transactions in fresh, fixed-CPU OCI VMs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile

CASES = ("fork", "clone", "clone3", "vfork", "clone-vfork", "clone3-vfork", "race", "fail-nth",
         "rwx-demand", "rwx-cow", "rwx-gup", "uffd", "uffd-fail-nth", "protect-data", "protect-uffd", "zombies", "return-storage")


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
    output = Path(tempfile.mkdtemp(prefix="gflux-fork-rewrite."))
    metadata = {name: {"path": str(getattr(args, name)), "sha256": digest(getattr(args, name))}
                for name in ("env", "image", "virtiofsd")}
    metadata.update(fixture_sha256=digest(args.rootfs / "bin/fork-rewrite"),
                    harness_sha256=digest(__file__), cases=args.case or CASES,
                    host_cpus=[2, 3, 4, 5], backend_cpu=0, memory="1G")
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    print(f"Evidence directory: {output}", flush=True)
    failures = []
    for mode in args.case or CASES:
        directory = output / mode
        directory.mkdir()
        config = {
            "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
            "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                        "args": ["/bin/fork-rewrite", mode], "env": ["PATH=/bin:/usr/bin"],
                        "cwd": "/", "noNewPrivileges": True},
            "mounts": [{"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                       {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
            "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
        }
        (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
        command = [str(args.env), "run-bundle", "--name", f"gflux-fork-{os.getpid()}-{mode}",
                   "--image", str(args.image), "--bundle", str(directory), "--console-log", str(directory / "boot.log"),
                   "--backend-cpu", "0", "--cpus", "4", "--memory", "1G", "--accel", "kvm",
                   "--host-cpus", "2,3,4,5", "--virtiofsd", str(args.virtiofsd)]
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, start_new_session=True)
        timed_out = False
        try:
            stdout, stderr = process.communicate(timeout=120)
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
        passed = (not timed_out and process.returncode == 0 and not stderr and
                  stdout.endswith(f"fork-rewrite {mode} passed\n".encode()))
        (directory / "result.json").write_text(json.dumps({"exit": process.returncode,
            "timed_out": timed_out, "passed": passed}) + "\n")
        print(f"{mode}: {'PASS' if passed else 'FAIL'} exit={process.returncode}", flush=True)
        if not passed:
            failures.append(mode)
    raise SystemExit(bool(failures))


if __name__ == "__main__":
    main()
