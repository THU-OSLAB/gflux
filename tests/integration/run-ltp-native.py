#!/usr/bin/env python3
"""Run a declared LTP manifest in fresh native OCI VMs; never execute tests on host."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shlex
import subprocess
import tempfile
import time


def digest(path):
    with open(path, "rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("env", "image", "rootfs", "ltp", "virtiofsd", "tests"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--host-cpus", default="2,3,4,5")
    parser.add_argument("--backend-cpu", type=int, default=0)
    parser.add_argument("--timeout", type=int, default=90)
    parser.add_argument("--memory", default="256M")
    parser.add_argument("--disk-tmp", action="store_true",
                        help="use a new per-test writable virtio-fs scratch directory instead of tmpfs")
    parser.add_argument("--disk-cache", choices=("mutable", "exclusive"),
                        help="cache contract for --disk-tmp (default: mutable); exclusive permits shared mmap")
    parser.add_argument("--guest-fs-devices", action="store_true",
                        help="prepare guest-only loop/FUSE/Btrfs nodes with /bin/ltp-devices, then exec original LTP argv")
    parser.add_argument("--output-parent", type=Path, default=Path("/tmp"))
    args = parser.parse_args()
    if args.disk_cache is not None and not args.disk_tmp:
        parser.error("--disk-cache requires --disk-tmp")
    args.disk_cache = args.disk_cache or "mutable"
    cpus = args.host_cpus.split(",")
    if (len(cpus) < 2 or any(not cpu.isdecimal() for cpu in cpus)
            or len(set(cpus)) != len(cpus) or args.timeout <= 0):
        parser.error("use distinct numeric host CPUs, at least sidecar + R3 CPU, and positive timeout")
    for name in ("env", "image", "rootfs", "ltp", "virtiofsd", "tests"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    # Do not alter either source tree. These empty mountpoints belong in the
    # caller's dedicated OCI rootfs, not the read-only LTP installation.
    for mountpoint in ("proc", "dev", "tmp", "ltp"):
        if not (args.rootfs / mountpoint).is_dir():
            parser.error(f"prepare rootfs mountpoint first: {args.rootfs / mountpoint}")
    cases = []
    for line in args.tests.read_text().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        suite, tag, command = line.split("\t")
        argv = shlex.split(command)
        if (not re.fullmatch(r"[A-Za-z0-9_-]+", suite)
                or not re.fullmatch(r"[A-Za-z0-9_-]+", tag) or not argv
                or not re.fullmatch(r"[A-Za-z0-9_.-]+", argv[0])):
            parser.error(f"invalid manifest row: {line}")
        executable = args.ltp / "testcases/bin" / argv[0]
        cases.append(dict(suite=suite, tag=tag, argv=argv, sha256=digest(executable)))
    if not cases or len({(case["suite"], case["tag"]) for case in cases}) != len(cases):
        parser.error("manifest must be nonempty with unique suite/tag pairs")
    output = Path(tempfile.mkdtemp(prefix="gflux-ltp-native.", dir=args.output_parent))
    print(f"Evidence directory: {output}", flush=True)
    metadata = dict(host=platform.uname()._asdict(), host_cpus=cpus,
                    backend_cpu=args.backend_cpu, vm_memory=args.memory,
                    external_timeout=args.timeout, cases=cases,
                    tmp_backend="virtiofs" if args.disk_tmp else "tmpfs",
                    tmp_cache=args.disk_cache if args.disk_tmp else None,
                    harness_sha256=digest(__file__), artifacts={})
    for name in ("env", "image", "tests", "virtiofsd"):
        path = getattr(args, name)
        metadata["artifacts"][name] = dict(path=str(path), sha256=digest(path))
    metadata["ltp_install"] = str(args.ltp)
    metadata["rootfs"] = str(args.rootfs)
    metadata["guest_fs_setup"] = args.guest_fs_devices
    if args.guest_fs_devices:
        metadata["guest_fs_helper_sha256"] = digest(args.rootfs / "bin/ltp-devices")
    mtab = args.rootfs / "etc/mtab"
    metadata["rootfs_mtab_link"] = os.readlink(mtab) if mtab.is_symlink() else None
    support = ("bin/bash", "bin/sh", "bin/cp", "etc/passwd", "etc/group", "etc/nsswitch.conf",
               "lib/x86_64-linux-gnu/libselinux.so.1", "lib/x86_64-linux-gnu/libacl.so.1",
               "lib/x86_64-linux-gnu/libattr.so.1", "lib/x86_64-linux-gnu/libpcre2-8.so.0")
    support += ("bin/ltp-devices", "bin/mke2fs", "bin/mkfs.ext2", "bin/mkfs.ext3", "bin/mkfs.ext4",
                "bin/mkfs.xfs", "bin/mkfs.btrfs", "bin/mkfs.vfat", "bin/mkfs.ntfs",
                "bin/mount.ntfs", "etc/mke2fs.conf")
    support += tuple("lib/x86_64-linux-gnu/" + library for library in (
        "libext2fs.so.2", "libcom_err.so.2", "libblkid.so.1", "libuuid.so.1", "libe2p.so.2",
        "libinih.so.1", "liburcu.so.8", "libudev.so.1", "libcap.so.2", "libntfs-3g.so.89"))
    metadata["rootfs_support_sha256"] = {
        name: digest(args.rootfs / name) if (args.rootfs / name).is_file() else None for name in support
    }
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    failures = 0
    with (output / "results.tsv").open("w", buffering=1) as results:
        results.write("suite\ttag\texit\tstatus\tseconds\tpassed\tfailed\tbroken\tskipped\twarnings\tlog\tcommand\n")
        for index, case in enumerate(cases, 1):
            bundle = output / f"bundle-{index:03d}-{case['tag']}"
            bundle.mkdir()
            config = {
                "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
                "process": {
                    "terminal": False, "user": {"uid": 0, "gid": 0},
                    # LTP's heartbeat treats getppid()==1 as a dead supervisor.
                    # Keep a shell parent, as in the original Flux LTP runner;
                    # the trailing status commands prevent shell exec elision.
                    "args": ["/bin/bash", "-c", '"$@"; result=$?; exit "$result"', "ltp-driver",
                             *(["/bin/ltp-devices"] if args.guest_fs_devices else []),
                             "/ltp/testcases/bin/" + case["argv"][0], *case["argv"][1:]],
                    "env": ["PATH=/ltp/testcases/bin:/ltp/bin:/bin:/usr/bin", "LTPROOT=/ltp", "TMPDIR=/tmp"],
                    "cwd": "/ltp/testcases/bin", "noNewPrivileges": True,
                },
                "mounts": [
                    dict(destination="/proc", type="proc", source="proc", options=["nosuid", "nodev", "noexec"]),
                    dict(destination="/dev", type="tmpfs", source="tmpfs", options=["nosuid", "mode=755", "size=1m"]),
                    dict(destination="/dev/shm", type="tmpfs", source="tmpfs", options=["nosuid", "nodev", "mode=1777", "size=16m"]),
                    dict(destination="/tmp", type="tmpfs", source="tmpfs", options=["nosuid", "nodev", "mode=1777", "size=64m"]),
                    dict(destination="/ltp", type="bind", source=str(args.ltp), options=["bind", "ro", "nosuid", "nodev"]),
                ],
                "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
            }
            if args.disk_tmp:
                scratch = output / f"scratch-{index:03d}-{case['tag']}"
                scratch.mkdir(mode=0o1777)
                scratch.chmod(0o1777)
                config["mounts"][3] = dict(destination="/tmp", type="bind", source=str(scratch),
                                           options=["bind", "rw", "nosuid", "nodev"])
                if args.disk_cache == "exclusive":
                    # This fresh scratch tree belongs to this case alone. No
                    # host/other VM writer is allowed until the VM has exited.
                    config["annotations"] = {"org.gflux.hostfs.bind-cache": json.dumps([
                        {"destination": "/tmp", "cache": "exclusive"}])}
            (bundle / "config.json").write_text(json.dumps(config, indent=2) + "\n")
            log = output / f"{index:03d}-{case['suite']}-{case['tag']}.log"
            boot_log = log.with_suffix(".boot.log")
            command = ["sudo", "-n", "env", "PATH=/usr/sbin:/usr/bin:/sbin:/bin",
                       "timeout", "--foreground", f"{args.timeout}s", str(args.env), "run-bundle",
                       "--name", f"gflux-ltp-{os.getpid()}-{index}", "--image", str(args.image),
                       "--bundle", str(bundle), "--console-log", str(boot_log),
                       "--backend-cpu", str(args.backend_cpu),
                       "--cpus", str(len(cpus)), "--memory", args.memory, "--accel", "kvm",
                       "--host-cpus", args.host_cpus, "--virtiofsd", str(args.virtiofsd)]
            started = time.monotonic()
            with log.open("w") as stream:
                process = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT, check=False)
            elapsed = time.monotonic() - started
            code = process.returncode
            content = log.read_text(errors="replace")
            # Runtime/native-kernel evidence belongs to the diagnostic UART,
            # not the application's binary-transparent stdout/stderr streams.
            boot_content = ""
            if boot_log.is_file():
                try:
                    boot_content = boot_log.read_text(errors="replace")
                except PermissionError:
                    boot = subprocess.run(["sudo", "-n", "cat", "--", str(boot_log)],
                                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)
                    boot_content = boot.stdout.decode(errors="replace")
            counts = {}
            for kind in ("passed", "failed", "broken", "skipped", "warnings"):
                matches = re.findall(r"^" + kind + r"\s+(\d+)\s*$", content, re.MULTILINE)
                counts[kind] = int(matches[-1]) if matches else None
            if "Kernel panic" in boot_content or "[gflux-monitor] panic:" in boot_content:
                status = "KERNEL_FAILURE"
            elif code == 124:
                status = "TIMEOUT"
            elif code == 0 and "TPASS" in content and "Flux runtime installed in guest mount view" in boot_content:
                status = "PASS_WITH_SKIPS" if counts["skipped"] else "PASS"
            elif code == 32:
                status = "SKIP"
            elif 0 < code < 64:
                status = "|".join(name for bit, name in ((1, "FAIL"), (2, "BROKEN"), (4, "WARN"), (32, "SKIP"))
                                  if code & bit) or "BROKEN"
            else:
                status = "BROKEN"
            # Preserve combined LTP exit masks and full logs; SKIP/WARN are
            # never promoted to PASS, and later cases still get independent VMs.
            failures += status != "PASS"
            count_fields = "\t".join(str(value) if value is not None else "unknown" for value in counts.values())
            results.write(f"{case['suite']}\t{case['tag']}\t{code}\t{status}\t{elapsed:.3f}\t{count_fields}\t{log.name}\t{shlex.join(case['argv'])}\n")
            print(f"{index}/{len(cases)} {case['tag']}: {status} exit={code} seconds={elapsed:.3f}", flush=True)
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
