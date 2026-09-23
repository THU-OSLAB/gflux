#!/usr/bin/env python3
"""Real host PTY resize/close -> guest Linux TTY, with no injected guest signals."""
import argparse
import errno
import fcntl
import hashlib
import json
import os
from pathlib import Path
import pty
import select
import signal
import struct
import subprocess
import tempfile
import termios
import time


def digest(path):
    with open(path, "rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def controlling_terminal():
    os.setsid()
    fcntl.ioctl(0, termios.TIOCSCTTY, 0)


def run_case(args, output, mode):
    directory = output / mode
    directory.mkdir()
    scratch = directory / "work"
    scratch.mkdir()
    config = {
        "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
        "process": {"terminal": True, "consoleSize": {"height": 30, "width": 100},
                    "user": {"uid": 0, "gid": 0},
                    "args": (["/missing-terminal-executable"] if mode == "exec-failure" else ["/bin/terminal-check", mode]),
                    "env": ["PATH=/bin:/usr/bin", "TERM=xterm"], "cwd": "/work", "noNewPrivileges": True},
        "mounts": [
            {"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
            {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]},
            {"destination": "/work", "type": "bind", "source": str(scratch), "options": ["bind", "rw", "nosuid", "nodev"]}],
        "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]},
    }
    (directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
    command = [str(args.env), "run-bundle", "--name", f"gflux-terminal-{os.getpid()}-{mode}",
               "--image", str(args.image), "--bundle", str(directory), "--backend-cpu", "0",
               "--cpus", "4", "--memory", "256M", "--accel", "kvm", "--host-cpus", "2,3,4,5",
               "--virtiofsd", str(args.virtiofsd)]
    master, slave = pty.openpty()
    # Deliberately differs from OCI consoleSize: startup must honor the bundle.
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 38, 109, 0, 0))
    original_termios = termios.tcgetattr(slave)
    original_flags = fcntl.fcntl(slave, fcntl.F_GETFL)
    captured = bytearray()
    stage = 0
    with (directory / "host.log").open("wb") as host_log:
        process = subprocess.Popen(command, stdin=slave, stdout=slave, stderr=host_log,
                                   preexec_fn=controlling_terminal)
        try:
            deadline = time.monotonic() + 60
            while time.monotonic() < deadline:
                if master >= 0 and select.select([master], [], [], 0.05)[0]:
                    try:
                        data = os.read(master, 8192)
                    except OSError as error:
                        if error.errno != errno.EIO:
                            raise
                        data = b""
                    captured.extend(data)
                elif master < 0:
                    time.sleep(0.01)
                if stage == 0 and b"TTY_READY initial=30x100" in captured:
                    if mode == "hangup":
                        os.close(master)
                        master = -1  # Real PTY closure, no kill()/signal injection.
                    else:
                        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 41, 117, 640, 480))
                    stage = 1
                elif mode == "resize" and stage == 1 and b"TTY_RESIZED stage=1 rows=41 cols=117" in captured:
                    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 55, 133, 640, 480))
                    stage = 2
                if process.poll() is not None:
                    # Read the supervisor's final already-written PTY output.
                    while master >= 0 and select.select([master], [], [], 0)[0]:
                        captured.extend(os.read(master, 8192))
                    break
            code = process.wait(timeout=1)
            if mode != "hangup":
                if mode == "resize":
                    assert code == 29 and stage == 2 and b"TTY_RESIZED stage=2 rows=55 cols=133" in captured, (code, stage, captured[-2000:])
                else:
                    assert code == 1 and stage == 0, (code, stage, captured[-2000:])
                    assert b"application exec errno=2" in captured, captured[-2000:]
                assert termios.tcgetattr(slave) == original_termios, "host termios not restored"
                assert fcntl.fcntl(slave, fcntl.F_GETFL) == original_flags, "host fd flags not restored"
            else:
                assert code == 27 and stage == 1, (code, stage, captured[-2000:])
                assert (scratch / "terminal-result").read_text() == "SIGHUP=1 SIGCONT=1 read_eof=1 write_eio=1 ioctl_eio=1\n"
            print(f"{mode}: PASS exit={code}", flush=True)
        finally:
            (directory / "terminal.log").write_bytes(captured)
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
            if master >= 0:
                os.close(master)
            os.close(slave)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("env", "image", "rootfs", "virtiofsd"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--case", choices=("resize", "hangup", "exec-failure"), action="append")
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("run the whole harness as root, without an intermediate sudo child")
    for name in ("env", "image", "rootfs", "virtiofsd"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    output = Path(tempfile.mkdtemp(prefix="gflux-terminal."))
    metadata = {name: {"path": str(getattr(args, name)), "sha256": digest(getattr(args, name))}
                for name in ("env", "image", "virtiofsd")}
    metadata["fixture_sha256"] = digest(args.rootfs / "bin/terminal-check")
    metadata["harness_sha256"] = digest(__file__)
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    print(f"Evidence directory: {output}", flush=True)
    for mode in args.case or ("resize", "hangup", "exec-failure"):
        run_case(args, output, mode)


if __name__ == "__main__":
    main()
