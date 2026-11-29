#!/usr/bin/env python3
"""Docker image -> independent OCI rootfs -> real gflux bash session."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tarfile
import tempfile
import time


def run(command, *, base=None, **kwargs):
    command = [str(value.relative_to(base)) if isinstance(value, Path) and base else str(value)
               for value in command]
    print("$ " + shlex.join(command), flush=True)
    return subprocess.run(command, check=True, cwd=base, **kwargs)


def extract_rootfs(archive, destination):
    with tarfile.open(archive) as stream:
        for entry in stream:
            # Absolute guest symlinks refer to the container root. Keep that
            # meaning while preventing host extraction from following outside it.
            if entry.issym() and entry.linkname.startswith("/"):
                entry.linkname = os.path.relpath(destination / entry.linkname.lstrip("/"),
                                                (destination / entry.name).parent)
            if entry.ischr() or entry.isblk() or entry.isfifo():
                continue
            stream.extract(entry, destination, filter="data")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--state", type=Path, default=Path("/mnt/u/tiankaifu/gflux-docker-playground"))
    parser.add_argument("--prepare", action="store_true", help="Export/configure only")
    parser.add_argument("--print-command", action="store_true", help="Print the prepared launch command")
    parser.add_argument("--details", action="store_true", help="Print the OCI configuration before launching")
    parser.add_argument("--quiet", action="store_true", help="Save virtiofsd diagnostics to a file")
    parser.add_argument("--host-cpus", default="2,4,6,8", help="host sidecar followed by guest CPUs")
    parser.add_argument("--host-cpu", type=int, default=0)
    parser.add_argument("--memory", default="5G")
    parser.add_argument("image", nargs="?", default="ubuntu:22.04")
    parser.add_argument("program", nargs=argparse.REMAINDER, help="Command after --; default interactive bash")
    args = parser.parse_args()
    assert os.geteuid() == 0, "Run through the shell wrapper or sudo"
    state = args.state.expanduser().resolve()
    assert state.is_absolute() and state != Path("/"), "Choose a dedicated playground directory"
    marker = state / ".gflux-docker-playground"
    if state.exists() and not marker.exists():
        assert set(p.name for p in state.iterdir()).issubset({"scripts", "bin", "images", "artifacts.json"}), \
            "Existing directory is not a managed playground"
    state.mkdir(parents=True, exist_ok=True)
    marker.touch()
    lock = (state / ".lock").open("a")
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    host_lock = open("/tmp/gflux-ltp.lock", "a")
    fcntl.flock(host_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    env_bin = state / "bin/gflux-manager"
    image = state / "images/gflux-oci.iso"
    daemon = state / "bin/virtiofsd"
    for file in [env_bin, image, daemon]:
        assert file.is_file(), f"Missing prepared runtime artifact: {file}"
    program = args.program or ["/bin/bash", "--noprofile", "--norc", "-i"]
    if program[0] == "--":
        program = program[1:]
    assert program
    print("Historical gflux reference command (shown for comparison):", flush=True)
    print("$ " + shlex.join(["docker", "run", "--rm", "-it", "--runtime=flux", args.image, *program]), flush=True)
    print("gflux imports the Docker filesystem and runs the OCI process in its VM.", flush=True)
    inspected = subprocess.run(["docker", "image", "inspect", args.image], capture_output=True, text=True)
    if inspected.returncode:
        run(["docker", "pull", args.image])
        inspected = run(["docker", "image", "inspect", args.image], capture_output=True, text=True)
    info = json.loads(inspected.stdout)[0]
    image_id = info["Id"]
    bundle = state / "bundles" / image_id.split(":")[-1][:16]
    rootfs = bundle / "rootfs"
    if not (bundle / "image.json").exists():
        bundle.mkdir(parents=True, exist_ok=True)
        assert not rootfs.exists(), "Incomplete prior export; inspect/remove it before retrying"
        temp = Path(tempfile.mkdtemp(prefix="export-", dir=bundle))
        container = None
        try:
            created = run(["docker", "create", image_id, "/bin/true"], capture_output=True, text=True)
            container = created.stdout.strip()
            run(["docker", "export", "--output", temp / "rootfs.tar", container], base=state)
            (temp / "rootfs").mkdir()
            extract_rootfs(temp / "rootfs.tar", temp / "rootfs")
            shutil.move(str(temp / "rootfs"), rootfs)
            (bundle / "image.json").write_text(json.dumps(info, indent=2) + "\n")
        finally:
            if container:
                run(["docker", "rm", container])
            shutil.rmtree(temp)
    (rootfs / "work").mkdir(exist_ok=True)
    config = {
        "ociVersion": "1.2.0", "root": {"path": "rootfs", "readonly": False},
        "process": {"terminal": True, "consoleSize": {"height": 32, "width": 110},
                    "user": {"uid": 0, "gid": 0}, "args": program,
                    "env": ["PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                            "HOME=/root", "TERM=xterm-256color", "LANG=C.UTF-8",
                            r"PS1=gflux-docker:\w# ", "HISTFILE=/root/.bash_history"],
                    "cwd": "/work", "noNewPrivileges": True},
        "mounts": [
            {"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
            {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=4m"]},
            {"destination": "/tmp", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=1777", "size=64m"]}],
        "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]}}
    (bundle / "config.json").write_text(json.dumps(config, indent=2) + "\n")
    cpus = [int(cpu) for cpu in args.host_cpus.split(",")]
    assert len(set(cpus)) == len(cpus) and args.host_cpu not in cpus
    command = [str(env_bin.relative_to(state)), "run-bundle", "--name", "gflux-docker-playground",
               "--bundle", str(bundle.relative_to(state)), "--image", str(image.relative_to(state)),
               "--virtiofsd", str(daemon.relative_to(state)),
               "--accel", "kvm", "--cpus", str(len(cpus)), "--memory", args.memory,
               "--host-cpus", args.host_cpus, "--host-cpu", str(args.host_cpu)]
    (bundle / "launch.json").write_text(json.dumps({"docker_image": args.image, "image_id": image_id,
        "command": command, "physical_cores": len(cpus) + 1, "host_sidecars": 1,
        "guest_cpus": len(cpus) - 1, "working_directory": str(state)}, indent=2) + "\n")
    print("\nOCI bundle: " + str(bundle.relative_to(state)), flush=True)
    if args.details:
        print(json.dumps(config, indent=2), flush=True)
    print("\nActual gflux launch command (from the playground directory):", flush=True)
    print("$ " + shlex.join(command), flush=True)
    print(f"Cores: {len(cpus)-1} guest CPUs + 1 host sidecar + 1 virtiofsd CPU; total {len(cpus)+1}.", flush=True)
    if args.prepare or args.print_command:
        return
    assert os.isatty(0) and os.isatty(1), "Interactive OCI run needs a terminal"
    runtime = state / "run"
    runtime.mkdir(exist_ok=True)
    print("\nStarting gflux; exit or Ctrl-D leaves bash. /work persists in this bundle.\n", flush=True)
    if args.quiet:
        log = runtime / f"launcher-{time.time_ns()}.log"
        print("Virtiofsd diagnostics: " + str(log.relative_to(state)), flush=True)
        with log.open("wb") as diagnostics:
            result = subprocess.run(command, cwd=state, stderr=diagnostics,
                                    env={**os.environ, "TMPDIR": str(runtime)})
    else:
        result = subprocess.run(command, cwd=state, env={**os.environ, "TMPDIR": str(runtime)})
    print(f"\ngflux session exited with status {result.returncode}", flush=True)
    raise SystemExit(result.returncode)


if __name__ == "__main__":
    main()
