#!/usr/bin/env python3
"""Run real guest pipe/EOF/backpressure checks; run this harness as root on the VM host."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import selectors
import signal
import socket
import subprocess
import tempfile
import time

TOTAL = 2 * 1024 * 1024 + 137
DATA = bytes((i * 37 + 11) & 255 for i in range(256)) * (TOTAL // 256) + bytes(
    (i * 37 + 11) & 255 for i in range(TOTAL % 256))
CASES = {"binary": 17, "early-output": 23, "broken-output": 24,
         "early-input": 25, "closed-signal": 26, "exec-failure": 1, "vm-quit": 1}


def quit_owned_vm(process):
    children = Path(f"/proc/{process.pid}/task/{process.pid}/children").read_text().split()
    for pid in children:
        try:
            argv = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")
        except FileNotFoundError:
            continue
        if Path(os.fsdecode(argv[0])).name != "qemu-system-x86_64":
            continue
        name = os.fsdecode(argv[argv.index(b"-name") + 1])
        assert name == f"gflux-streams-{os.getpid()}-vm-quit,debug-threads=on"
        address = os.fsdecode(argv[argv.index(b"-qmp") + 1])
        assert address.startswith(f"unix:/tmp/gflux-hostfs-{process.pid}-")
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
            connection.settimeout(3)
            connection.connect(address[5:].split(",")[0])
            with connection.makefile("rb") as messages:
                assert "QMP" in json.loads(messages.readline())
                for operation in ("qmp_capabilities", "quit"):
                    connection.sendall(json.dumps({"execute": operation}).encode() + b"\n")
                    while True:
                        message = json.loads(messages.readline())
                        if "return" in message:
                            break
                        assert "error" not in message, message
        return
    raise RuntimeError("owned QEMU process not found for quit test")


def run_case(args, output, mode, expected):
    bundle = output / mode
    bundle.mkdir()
    config = {
        "ociVersion": "1.2.0", "root": {"path": str(args.rootfs), "readonly": True},
        "process": {"terminal": False, "user": {"uid": 0, "gid": 0},
                    "args": (["/missing-stdio-test-executable"] if mode == "exec-failure" else
                             ["/bin/stdio-check", "closed-signal" if mode == "vm-quit" else mode]),
                    "env": ["PATH=/bin:/usr/bin"],
                    "cwd": "/", "noNewPrivileges": True},
        "mounts": [
            {"destination": "/proc", "type": "proc", "source": "proc", "options": ["nosuid", "nodev", "noexec"]},
            {"destination": "/dev", "type": "tmpfs", "source": "tmpfs", "options": ["nosuid", "mode=755", "size=1m"]}],
        "linux": {"namespaces": [{"type": "mount"}, {"type": "pid"}]}}
    (bundle / "config.json").write_text(json.dumps(config, indent=2) + "\n")
    command = [str(args.env), "run-bundle", "--bundle", str(bundle), "--image", str(args.image),
               "--name", f"gflux-streams-{os.getpid()}-{mode}", "--console-log", str(bundle / "boot.log"),
               "--backend-cpu", "0", "--cpus", "4", "--memory", "256M", "--accel", "kvm",
               "--host-cpus", "2,3,4,5", "--virtiofsd", str(args.virtiofsd)]
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, start_new_session=True)
    selector = selectors.DefaultSelector()
    streams = {"stdout": process.stdout, "stderr": process.stderr}
    captured = {"stdout": bytearray(), "stderr": bytearray()}
    closed = set()
    sent = 0
    signalled = False
    broken_input = False
    early_eof = False
    stdout_resume = None
    output_paused = False
    started = time.monotonic()
    payload = DATA if mode == "binary" else b"Z" * (4 * 1024 * 1024) if mode == "early-input" else b""
    for label, stream in streams.items():
        os.set_blocking(stream.fileno(), False)
        selector.register(stream, selectors.EVENT_READ, label)
    os.set_blocking(process.stdin.fileno(), False)
    if payload:
        selector.register(process.stdin, selectors.EVENT_WRITE, "stdin")
    elif mode != "early-output":
        process.stdin.close()
    try:
        while time.monotonic() - started < 40:
            if stdout_resume is not None and time.monotonic() >= stdout_resume:
                selector.register(process.stdout, selectors.EVENT_READ, "stdout")
                stdout_resume = None
            # Keep stdout unread initially to exercise backpressure while stderr drains.
            for key, _ in selector.select(0.05):
                label = key.data
                if label == "stdin":
                    try:
                        count = os.write(process.stdin.fileno(), payload[sent:sent + 3071])
                        sent += count
                        if sent == len(payload):
                            selector.unregister(process.stdin)
                            process.stdin.close()
                    except BlockingIOError:
                        pass
                    except BrokenPipeError:
                        selector.unregister(process.stdin)
                        process.stdin.close()
                        broken_input = True
                    continue
                if mode == "binary" and label == "stdout" and not output_paused:
                    selector.unregister(process.stdout)
                    stdout_resume = time.monotonic() + 0.5
                    output_paused = True
                    continue
                try:
                    data = os.read(key.fileobj.fileno(), 2053)
                except BlockingIOError:
                    continue
                if data:
                    captured[label].extend(data)
                    if mode == "broken-output" and label == "stdout":
                        selector.unregister(key.fileobj)
                        key.fileobj.close()
                        closed.add(label)
                else:
                    selector.unregister(key.fileobj)
                    key.fileobj.close()
                    closed.add(label)
                    if mode == "early-output" and label == "stdout":
                        early_eof = process.poll() is None
                        os.write(process.stdin.fileno(), b"Q")
                        process.stdin.close()
            if mode == "early-input" and broken_input and captured["stdout"] == b"CLOSED" and not signalled:
                process.send_signal(signal.SIGTERM)
                signalled = True
            if mode == "closed-signal" and len(closed) == 2 and not signalled:
                early_eof = process.poll() is None
                process.send_signal(signal.SIGINT)
                signalled = True
            if mode == "vm-quit" and len(closed) == 2 and not signalled:
                early_eof = process.poll() is None
                quit_owned_vm(process)
                signalled = True
            if process.poll() is not None and len(closed) == 2:
                break
        else:
            raise RuntimeError(f"{mode}: timeout, sent={sent}, closed={closed}")
        code = process.wait(timeout=1)
        stdout, stderr = bytes(captured["stdout"]), bytes(captured["stderr"])
        (bundle / "stdout.bin").write_bytes(stdout)
        (bundle / "stderr.bin").write_bytes(stderr)
        assert code == expected, (mode, code, stderr[-256:])
        if mode == "binary":
            assert output_paused
            assert stdout == DATA and stderr == bytes(byte ^ 0x5a for byte in DATA), (len(stdout), len(stderr))
        elif mode == "early-output":
            assert early_eof and not stdout and stderr == b"READYDONE"
        elif mode == "broken-output":
            assert stdout and set(stdout) == {ord("X")} and stderr == b"EPIPE"
        elif mode == "early-input":
            assert broken_input and signalled and stdout == b"CLOSED" and not stderr
        elif mode == "closed-signal":
            assert early_eof and signalled and not stdout and not stderr
        elif mode == "vm-quit":
            assert early_eof and signalled and not stdout and not stderr
        elif mode == "exec-failure":
            assert not stdout and b"guest OCI bootstrap failed" in stderr
            assert "application exec errno=2" in (bundle / "boot.log").read_text()
        print(f"{mode}: PASS exit={code} stdout={len(stdout)} stderr={len(stderr)}", flush=True)
    finally:
        if process.poll() is None:
            process.send_signal(signal.SIGTERM)
            try:
                process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=3)
        selector.close()
        for stream in (process.stdin, process.stdout, process.stderr):
            if not stream.closed:
                stream.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("env", "image", "rootfs", "virtiofsd"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--case", choices=CASES, action="append")
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("run the entire harness as root so no sudo monitor keeps application pipes open")
    for name in ("env", "image", "rootfs", "virtiofsd"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    output = Path(tempfile.mkdtemp(prefix="gflux-streams."))
    metadata = {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in (
        ("env", args.env), ("image", args.image), ("fixture", args.rootfs / "bin/stdio-check"))}
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    print(f"Evidence directory: {output}", flush=True)
    for mode in args.case or CASES:
        run_case(args, output, mode, CASES[mode])


if __name__ == "__main__":
    main()
