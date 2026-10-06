#!/usr/bin/env python3
"""Report each real ELF corpus member separately; never hide admission failures."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import shutil
import subprocess
import tempfile

LIBRARIES = ("libc.so.6", "libm.so.6", "ld-linux-x86-64.so.2", "libz.so.1",
             "libcrypto.so.3", "libstdc++.so.6", "libgcc_s.so.1")


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("env", "image", "rootfs", "virtiofsd"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--library", choices=LIBRARIES, action="append")
    parser.add_argument("--cpus", type=int, choices=(2, 4), default=4)
    parser.add_argument("--measure", action="store_true", help="warm/read original bytes and report patch density; original host runtime, fixed 2 GHz")
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("run the complete VM harness as root")
    for name in ("env", "image", "rootfs", "virtiofsd"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    selected = args.library or LIBRARIES
    output = Path(tempfile.mkdtemp(prefix="gflux-rewrite-libraries."))
    metadata = {name: {"path": str(getattr(args, name)), "sha256": digest(getattr(args, name))}
                for name in ("env", "image", "virtiofsd")}
    metadata.update(fixture_sha256=digest(args.rootfs / "bin/rewrite-libraries"),
                    libraries={name: digest(args.rootfs / "corpus" / name) for name in selected},
                    host_cpus=list(range(2, 2 + args.cpus)), backend_cpu=0, memory="1G", measure=args.measure)
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    shutil.copy2(args.rootfs / "bin/rewrite-libraries", output / "rewrite-libraries")
    shutil.copy2(Path(__file__).parent.parent / "apps/rewrite-libraries.c", output / "rewrite-libraries.c")
    print(f"Evidence directory: {output}", flush=True)
    failures = []
    for name in selected:
        if args.measure:
            for cpu in (0, *range(2, 2 + args.cpus)):
                for bound in ("scaling_min_freq", "scaling_max_freq"):
                    assert Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/{bound}").read_text().strip() == "2000000"
        directory = output / name
        directory.mkdir()
        config = {
            "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
            "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                        "args": ["/bin/rewrite-libraries", "/corpus/" + name],
                        "env": ["PATH=/bin:/usr/bin"], "cwd": "/", "noNewPrivileges": True},
            "mounts": [{"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                       {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
            "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
        }
        if args.measure:
            config["process"]["args"] = ["/native-runtime/ld-linux-x86-64.so.2", "--library-path",
                                         "/native-runtime", *config["process"]["args"]]
            config["process"]["env"] += ["LD_BIND_NOW=1", "GFLUX_REWRITE_MEASURE=1"]
        (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
        command = [str(args.env), "run-bundle", "--name", f"gflux-corpus-{os.getpid()}",
                   "--image", str(args.image), "--bundle", str(directory),
                   "--console-log", str(directory / "boot.log"), "--backend-cpu", "0",
                   "--cpus", str(args.cpus), "--memory", "1G", "--accel", "kvm", "--host-cpus", ",".join(str(cpu) for cpu in range(2, 2 + args.cpus)),
                   "--virtiofsd", str(args.virtiofsd)]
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
                  b"rewrite-libraries passed: files=1 segments=" in stdout)
        (directory / "result.json").write_text(json.dumps({"exit": process.returncode,
            "timed_out": timed_out, "passed": passed}) + "\n")
        print(f"{name}: {'PASS' if passed else 'FAIL'} exit={process.returncode}", flush=True)
        if not passed:
            failures.append(name)
    raise SystemExit(bool(failures))


if __name__ == "__main__":
    main()
