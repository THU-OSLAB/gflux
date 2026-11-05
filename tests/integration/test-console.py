#!/usr/bin/env python3
"""Drive the guest TTY regression through VM stdio, never execute it on host."""
import os
import select
import signal
import subprocess
import sys
import time


def main():
    command = sys.argv[1:]
    if command[:1] == ["--"]:
        command = command[1:]
    if not command:
        raise SystemExit("usage: test-console.py -- VM_RUNNER [ARGS...]")
    stages = [
        (b"[gflux-tty] CANON READY", b"gflux tty input\n"),
        (b"[gflux-tty] EOF READY", b"\x04"),
        (b"[gflux-tty] RAW READY", b"\x01\x03\x04\x7f"),
        (b"[gflux-tty] INT READY", b"\x03"),
        (b"[gflux-tty] STOP READY", b"\x1a"),
    ]
    success = b"[gflux-tty] passed: controlling_tty=1 canonical=1 raw=1 eof=1 sigint=1 job_control=1 winsize=1 mpk=1"
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, start_new_session=True)
    output, stage = b"", 0
    deadline = time.monotonic() + 60
    try:
        while time.monotonic() < deadline:
            ready, _, _ = select.select([process.stdout], [], [], 0.2)
            if not ready:
                if process.poll() is not None:
                    raise RuntimeError("VM exited before TTY acceptance")
                continue
            chunk = os.read(process.stdout.fileno(), 8192)
            if not chunk:
                raise RuntimeError("VM console closed before TTY acceptance")
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
            output += chunk
            if any(marker in output for marker in [b"FAILED:", b"Kernel panic", b"[gflux-monitor] panic:"]):
                raise RuntimeError("guest failure")
            if stage < len(stages) and stages[stage][0] in output:
                process.stdin.write(stages[stage][1])
                process.stdin.flush()
                stage += 1
            if success in output:
                if stage != len(stages):
                    raise RuntimeError("guest skipped a terminal interaction")
                print("Native guest TTY interaction passed")
                return
        raise RuntimeError("TTY interaction timed out")
    finally:
        if process.poll() is None:
            os.killpg(process.pid, signal.SIGTERM)
        try:
            process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.communicate()


if __name__ == "__main__":
    main()
