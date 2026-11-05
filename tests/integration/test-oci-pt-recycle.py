#!/usr/bin/env python3
"""Exercise THP collapse/COW/split and table recycling in fresh OCI VMs."""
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("env", "image", "rootfs", "virtiofsd"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--runtime", default="/backends/linux")
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("run the VM harness as root")
    for name in ("env", "image", "rootfs", "virtiofsd"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    runtime = Path(args.runtime)
    if not runtime.is_absolute() or ".." in runtime.parts:
        parser.error("runtime must be an absolute guest path without '..'")
    output = Path(tempfile.mkdtemp(prefix="gflux-pt-recycle."))
    metadata = {name: {"path": str(getattr(args, name)), "sha256": digest(getattr(args, name))}
                for name in ("env", "image", "virtiofsd")}
    metadata.update(fixture_sha256=digest(args.rootfs / "bin/pt-recycle"),
                    source_sha256=digest(Path(__file__).parent.parent / "apps/pt-recycle.c"),
                    harness_sha256=digest(Path(__file__)),
                    libc_sha256=digest(args.rootfs / runtime.relative_to("/") / "libc.so.6"),
                    loader_sha256=digest(args.rootfs / runtime.relative_to("/") / "ld-linux-x86-64.so.2"),
                    runtime=str(runtime), vcpu_counts=[2, 4], backend_cpu=0)
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    print(f"Evidence directory: {output}", flush=True)
    failed = False
    for cpus in (2, 4):
        directory = output / f"cpus-{cpus}"
        directory.mkdir()
        config = {
            "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
            "annotations": {"org.gflux.exec-image": "immutable-root"},
            "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                        "args": [str(runtime / "ld-linux-x86-64.so.2"), "--library-path",
                                 str(runtime), "/bin/pt-recycle"],
                        "env": ["PATH=/bin:/usr/bin", "LD_BIND_NOW=1"], "cwd": "/",
                        "noNewPrivileges": True},
            "mounts": [{"destination": "/proc", "type": "proc", "source": "proc",
                        "options": ["nosuid", "nodev", "noexec"]},
                       {"destination": "/dev", "type": "tmpfs", "source": "tmpfs",
                        "options": ["nosuid", "mode=755", "size=1m"]}],
            "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
        }
        (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
        command = [str(args.env), "run-bundle", "--name", f"pt-recycle-{os.getpid()}-{cpus}",
                   "--image", str(args.image), "--bundle", str(directory),
                   "--console-log", str(directory / "boot.log"), "--backend-cpu", "0",
                   "--cpus", str(cpus), "--host-cpus", ",".join(map(str, range(2, 2 + cpus))),
                   "--memory", "1G", "--accel", "kvm", "--virtiofsd", str(args.virtiofsd)]
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, start_new_session=True)
        timed_out = False
        try:
            stdout, stderr = process.communicate(timeout=90)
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
                  stdout.endswith(b"PT_RECYCLE passed: rounds=16 collapse=1 cow=1 split=1 unmap=1\n"))
        (directory / "result.json").write_text(json.dumps({"passed": passed,
            "exit": process.returncode, "timed_out": timed_out}) + "\n")
        print(f"cpus={cpus}: {'PASS' if passed else 'FAIL'}", flush=True)
        failed |= not passed
    raise SystemExit(failed)


if __name__ == "__main__":
    main()
