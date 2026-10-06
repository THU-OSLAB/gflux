#!/usr/bin/env python3
"""Single-CPU AE Table 5, unchanged benchmark ELFs and iteration budgets."""
import argparse
import contextlib
import ctypes
import fcntl
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import signal
import stat
import statistics
import subprocess
import tempfile
import time

CASES = {
    **{name: ("bench", [name], name) for name in
       ("yield", "gettid", "getpid", "usleep", "condvar", "pthread_create")},
    "yield_proc": ("bench_multiproc", ["yield", "4", "5000"], "yield_proc"),
    "fork_1w1c": ("bench_multiproc", ["fork", "1", "2000"], "fork"),
}
STOP_SIGNALS = {signal.SIGINT, signal.SIGTERM, signal.SIGHUP}
CHILDREN = set()
LIBC = ctypes.CDLL(None, use_errno=True)


def digest(path):
    with open(path, "rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def check_config(path, architecture, mpk):
    config = path.read_text()
    values = dict(line.split("=", 1) for line in config.splitlines()
                  if line.startswith("CONFIG_") and "=" in line)
    required = {"CONFIG_MMU": "y",
                f"CONFIG_{architecture}_MAX_CPUS": "1", "CONFIG_PREEMPT_NONE": "y", "CONFIG_HZ": "100"}
    if any(values.get(key) != value for key, value in required.items()) or values.get("CONFIG_SMP") == "y":
        raise RuntimeError(f"not the required UP/PREEMPT_NONE/HZ100 configuration: {path}")
    mpk_key = f"CONFIG_{architecture}_MPK"
    if ((mpk == "on" and values.get(mpk_key) != "y") or
            (mpk == "off" and f"# {mpk_key} is not set" not in config.splitlines())):
        raise RuntimeError(f"MPK setting differs from the requested {mpk} mode: {path}")
    if architecture == "GFLUX" and any(values.get(key) == "y" for key in
                                       ("CONFIG_GFLUX_SELFTEST", "CONFIG_GFLUX_PATH_STATS")):
        raise RuntimeError("gFlux timing image must disable selftest/path-stat instrumentation")


def interrupted(number, _frame):
    raise InterruptedError(f"received signal {number}")


@contextlib.contextmanager
def deferred_signals():
    previous = signal.pthread_sigmask(signal.SIG_BLOCK, STOP_SIGNALS)
    try:
        yield previous
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, previous)


def start(command, **kwargs):
    parent = os.getpid()
    with deferred_signals() as previous:
        def child_setup():
            if LIBC.prctl(1, signal.SIGKILL, 0, 0, 0) or os.getppid() != parent:
                os._exit(127)
            signal.pthread_sigmask(signal.SIG_SETMASK, previous)
        process = subprocess.Popen(command, start_new_session=True,
                                   preexec_fn=child_setup, **kwargs)
        CHILDREN.add(process)
    return process


def stop(process):
    if process.poll() is None:
        os.killpg(process.pid, signal.SIGTERM)
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
    CHILDREN.discard(process)


def active_kvm_users():
    users = set()
    for process in Path("/proc").iterdir():
        if not process.name.isdecimal():
            continue
        try:
            for descriptor in (process / "fd").iterdir():
                try:
                    target = os.readlink(descriptor)
                except FileNotFoundError:
                    continue
                if "kvm-vm" in target or "kvm-vcpu" in target or target == "/dev/kvm":
                    users.add(int(process.name))
        except (FileNotFoundError, ProcessLookupError):
            continue
    return sorted(users)


@contextlib.contextmanager
def module_session(module, output):
    """Own only a newly loaded Flux module and newly created 0600 device nodes."""
    lock = os.open("/tmp/flux-ltp.lock", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    loaded, nodes = False, []
    state = {"path": str(module), "sha256": digest(module), "loaded": False}
    try:
        if not stat.S_ISREG(os.fstat(lock).st_mode):
            raise RuntimeError("Flux lock is not a regular file")
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if Path("/sys/module/flux").exists():
            raise RuntimeError("Flux module is already loaded; will not replace it")
        if active_kvm_users():
            raise RuntimeError("live KVM users; Flux owns the posted-interrupt wakeup callback")
        for name in ("flux", "flux-iokd"):
            if subprocess.run(["pgrep", "-x", name], stdout=subprocess.DEVNULL).returncode == 0:
                raise RuntimeError(f"existing {name} process; refusing shared runtime mutation")
        paths = [Path("/dev/flux"), Path("/dev/flux_uintr"), Path("/dev/flux_mm")]
        if any(path.exists() or path.is_symlink() for path in paths):
            raise RuntimeError("existing Flux device node; refusing to overwrite it")
        name = subprocess.check_output(["modinfo", "-F", "name", str(module)], text=True).strip()
        vermagic = subprocess.check_output(["modinfo", "-F", "vermagic", str(module)], text=True).strip()
        version = subprocess.check_output(["modinfo", "-F", "srcversion", str(module)], text=True).strip()
        if name != "flux" or vermagic.split()[0] != platform.release():
            raise RuntimeError("module name/kernel vermagic mismatch")
        restore = subprocess.check_output(["modinfo", "-F", "gflux_kvm_wakeup_restore", str(module)], text=True).strip()
        if restore != "1":
            raise RuntimeError("module lacks the reviewed saved-callback restoration fix; refusing load")
        state.update(vermagic=vermagic, srcversion=version)
        with deferred_signals():
            subprocess.run(["insmod", str(module)], check=True)
            loaded = state["loaded"] = True
            majors = [int(line.split()[0]) for line in Path("/proc/devices").read_text().splitlines()
                      if len(line.split()) == 2 and line.split()[1] == "flux"]
            if len(majors) != 1:
                raise RuntimeError("ambiguous Flux character-device major")
            for minor, path in enumerate(paths):
                os.mknod(path, stat.S_IFCHR | 0o600, os.makedev(majors[0], minor))
                nodes.append((path, path.stat().st_ino, path.stat().st_rdev))
            (output / "module-state.json").write_text(json.dumps(state, indent=2) + "\n")
        yield
    finally:
        # Children are stopped before releasing their backing module.
        with deferred_signals():
            for process in list(CHILDREN):
                stop(process)
            if loaded:
                current = Path("/sys/module/flux/srcversion")
                if current.exists() and current.read_text().strip() != state["srcversion"]:
                    raise RuntimeError("module identity changed; refusing to unload another module")
                deadline = time.monotonic() + 10
                refs = Path("/sys/module/flux/refcnt")
                while refs.exists() and refs.read_text().strip() != "0" and time.monotonic() < deadline:
                    time.sleep(0.1)
                if current.exists():
                    # Never use force_rmmod or unload a busy module.
                    subprocess.run(["rmmod", "flux"], check=True)
                state["loaded"] = False
                for path, inode, device in nodes:
                    actual = path.lstat()
                    if not stat.S_ISCHR(actual.st_mode) or actual.st_ino != inode or actual.st_rdev != device:
                        raise RuntimeError(f"device identity changed; preserving {path}")
                    path.unlink()
                (output / "module-state.json").write_text(json.dumps(state, indent=2) + "\n")
            os.close(lock)


def sample(args, output, system, case, repetition, serial):
    binary, argv, label = CASES[case]
    directory = output / f"{serial:03d}-{system}-{case}-{repetition}"
    directory.mkdir()
    guest_env = ["LANG=C", "PATH=/usr/bin:/bin", "LD_BIND_NOW=1",
                 "BENCH_ROUNDS=1000000", "BENCH_ROUNDS_SHORT=1000"]
    iokd = None
    with tempfile.TemporaryDirectory(prefix="gflux-t5-") as sockets, \
            (directory / "stdout.log").open("wb") as stdout, \
            (directory / "stderr.log").open("wb") as stderr, \
            (directory / "iokd.log").open("wb") as iokd_log:
        try:
            if system == "gflux":
                config = {
                    "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
                    "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                                "args": [f"/microbench/{binary}", *argv], "env": guest_env,
                                "cwd": "/", "noNewPrivileges": True},
                    "mounts": [
                        {"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
                        {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]},
                        {"destination": "/microbench", "type": "bind", "source": str(args.bench_dir), "options": ["bind", "ro", "nosuid", "nodev"]}],
                    "annotations": {"org.gflux.hostfs.bind-cache": json.dumps([{"destination": "/microbench", "cache": "immutable"}])},
                    "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
                }
                (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
                command = [str(args.env), "run-bundle", "--name", f"gflux-t5-{os.getpid()}-{serial}",
                           "--image", str(args.image), "--bundle", str(directory),
                           "--console-log", str(directory / "boot.log"), "--backend-cpu", "4",
                           "--cpus", "2", "--memory", "384M", "--accel", "kvm", "--host-cpus", "2,3",
                           "--virtiofsd", str(args.virtiofsd)]
                cwd = None
            elif system == "host-linux":
                # The original benchmark maps its logical CPU 0 to the first
                # allowed CPU. Keep the same physical worker CPU as gFlux.
                command = ["taskset", "-c", "3", str(args.bench_dir / binary), *argv]
                cwd = None
            else:
                socket = str(Path(sockets) / "iokd.sock")
                config = {"mem_size": "256M", "iok_sock_path": socket,
                          "ld_path": "/third-party/install/lib/ld-linux-x86-64.so.2",
                          "env": guest_env + ["LD_LIBRARY_PATH=/third-party/install/lib:/lib/x86_64-linux-gnu:/usr/lib/x86_64-linux-gnu"],
                          "hostfs_mounts": ["/lib:/lib", "/lib64:/lib64", "/bin:/bin", "/usr:/usr", "/etc:/etc",
                                            str(args.bench_dir) + ":/microbench"]}
                (directory / "run.json").write_text(json.dumps(config, indent=2) + "\n")
                (directory / "iokd.json").write_text(json.dumps({"cpu_range": "2-4", "sock_path": socket, "no_network": True}) + "\n")
                iokd = start(["taskset", "-c", "2-4", str(args.flux_dir / "build/flux-iokd"),
                              "-c", str(directory / "iokd.json")], stdin=subprocess.DEVNULL,
                             stdout=iokd_log, stderr=subprocess.STDOUT, cwd=args.flux_dir)
                deadline = time.monotonic() + 10
                while not Path(socket).is_socket():
                    if iokd.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError(f"Flux iokd failed; see {directory}")
                    time.sleep(0.05)
                command = ["taskset", "-c", "2-4", str(args.flux_dir / "build/flux"),
                           "--multiproc", "-c", str(directory / "run.json"), "--", f"/microbench/{binary}", *argv]
                cwd = args.flux_dir
            (directory / "command.json").write_text(json.dumps(command) + "\n")
            process = start(command, stdin=subprocess.DEVNULL, stdout=stdout,
                            stderr=stderr, cwd=cwd)
            began, timed_out = time.monotonic(), False
            try:
                code = process.wait(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                timed_out = True
                stop(process)
                code = process.returncode
            elapsed = time.monotonic() - began
            CHILDREN.discard(process)
        finally:
            if iokd is not None:
                stop(iokd)
    text = (directory / "stdout.log").read_text(errors="replace")
    if system == "flux":
        # The AE Flux runner parses its combined output log.
        text += "\n" + (directory / "stderr.log").read_text(errors="replace")
    text = text.replace("\r", "")
    values = re.findall(r"^RESULT\t" + re.escape(label) + r"\t([0-9]+(?:\.[0-9]+)?)\tcycles/op$", text, re.M)
    value = float(values[0]) if len(values) == 1 else None
    passed = not timed_out and code == 0 and value is not None and math.isfinite(value) and value > 0
    result = {"system": system, "case": case, "repeat": repetition, "exit": code,
              "timed_out": timed_out, "status": "PASS" if passed else "FAIL",
              "cycles_per_op": value, "seconds": elapsed, "directory": str(directory)}
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("env", "image", "gflux-config", "rootfs", "virtiofsd", "bench-dir", "output-parent"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--flux-dir", type=Path, help="required only when measuring Flux")
    parser.add_argument("--module", type=Path, help="explicitly load this matching Flux module temporarily")
    parser.add_argument("--mpk", choices=("off", "on"), default="off")
    parser.add_argument("--system", choices=("gflux", "flux", "host-linux"), action="append")
    parser.add_argument("--case", choices=CASES, action="append")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--timeout", type=int, default=300)
    args = parser.parse_args()
    if os.geteuid() or args.repeats <= 0 or args.timeout <= 0:
        parser.error("requires root and positive repeat/timeout values")
    for name in ("env", "image", "gflux_config", "rootfs", "virtiofsd", "bench_dir", "output_parent"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    # Native timing is the safe default. Flux requires an explicit matching
    # module and must never be loaded as a side effect of omitting --system.
    systems = args.system or ["gflux", "host-linux"]
    if "flux" in systems:
        if not args.module or not args.flux_dir:
            parser.error("Flux runs require --module and --flux-dir")
        args.flux_dir = args.flux_dir.resolve(strict=True)
    if not (args.rootfs / "microbench").is_dir():
        parser.error("prepare the dedicated rootfs /microbench mountpoint first")
    check_config(args.gflux_config, "GFLUX", args.mpk)
    if "flux" in systems:
        check_config(args.flux_dir / "build/kernel/.config", "FLUX", args.mpk)
    for sig in STOP_SIGNALS:
        signal.signal(sig, interrupted)
    parent = os.getppid()
    if LIBC.prctl(1, signal.SIGTERM, 0, 0, 0) or os.getppid() != parent:
        raise RuntimeError("cannot establish supervisor parent ownership")
    os.sched_setaffinity(0, {4})
    output = Path(tempfile.mkdtemp(prefix="table5-", dir=args.output_parent))
    paths = {"env": args.env, "image": args.image, "gflux_config": args.gflux_config, "virtiofsd": args.virtiofsd,
             **{binary: args.bench_dir / binary for binary in ("bench", "bench_multiproc")}}
    if "flux" in systems:
        paths.update({"flux": args.flux_dir / "build/flux", "iokd": args.flux_dir / "build/flux-iokd",
                      "flux_config": args.flux_dir / "build/kernel/.config",
                      "flux_libc": args.flux_dir / "third-party/install/lib/libc.so.6"})
    metadata = {"host": platform.uname()._asdict(), "systems": systems, "mpk": args.mpk, "cases": args.case or list(CASES),
                "repeats": args.repeats, "timeout": args.timeout, "rounds": 1000000, "short_rounds": 1000,
                "worker_cpu": 3, "sidecar_dataplane_cpu": 2, "backend_control_cpu": 4,
                "gflux_vm_memory": "384M", "flux_memory": "256M", "harness_sha256": digest(__file__),
                "artifacts": {name: {"path": str(path), "sha256": digest(path)} for name, path in paths.items()},
                "lscpu": subprocess.check_output(["lscpu"], text=True)}
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    print(f"Evidence directory: {output}", flush=True)
    results = []
    try:
        for repetition in range(1, args.repeats + 1):
            # Flux borrows the KVM posted-interrupt callback. Alternate whole
            # system phases and unload it before starting any gFlux/KVM VM.
            for system in systems if repetition % 2 else list(reversed(systems)):
                if system == "flux":
                    session_output = output / f"module-session-{repetition}"
                    session_output.mkdir()
                    session = module_session(args.module.resolve(strict=True), session_output)
                else:
                    if Path("/sys/module/flux").exists():
                        raise RuntimeError("refusing KVM measurements while Flux module is loaded")
                    users = active_kvm_users()
                    if users:
                        raise RuntimeError(f"other KVM users make timing nonexclusive: {sorted(users)}")
                    session = contextlib.nullcontext()
                with session:
                    for case in args.case or CASES:
                        result = sample(args, output, system, case, repetition, len(results) + 1)
                        results.append(result)
                        (output / "results.json").write_text(json.dumps(results, indent=2) + "\n")
                        print(f"{system} {case} #{repetition}: {result['status']} cycles/op={result['cycles_per_op']}", flush=True)
                        if result["status"] != "PASS":
                            raise RuntimeError(f"failed sample; see {result['directory']}")
                    if system != "flux":
                        users = active_kvm_users()
                        if users:
                            raise RuntimeError(f"KVM user appeared during timing phase: {sorted(users)}")
        for name, path in paths.items():
            if digest(path) != metadata["artifacts"][name]["sha256"]:
                raise RuntimeError(f"artifact changed during measurement: {name}")
    finally:
        for process in list(CHILDREN):
            stop(process)
    summary = {system: {case: statistics.median([r["cycles_per_op"] for r in results if r["system"] == system and r["case"] == case])
                        for case in args.case or CASES} for system in systems}
    (output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2), flush=True)


if __name__ == "__main__":
    main()
