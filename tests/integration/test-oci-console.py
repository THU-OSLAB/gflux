#!/usr/bin/env python3
"""Exercise real interactive OCI bash through the supervised VM's stdio."""
import os
import select
import signal
import subprocess
import sys
import time


def main():
    command = sys.argv[1:]
    skip_runtime = command[:1] == ["--skip-runtime-probe"]
    if skip_runtime:
        command = command[1:]
    io_only = command[:1] == ["--io-only"]
    if io_only:
        command = command[1:]
    if command[:1] == ["--"]:
        command = command[1:]
    if not command:
        raise SystemExit("usage: test-oci-console.py -- VM_RUNNER [ARGS...]")
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, start_new_session=True)
    output, stage, due = b"", 0, None
    deadline = time.monotonic() + 60

    def send(value):
        process.stdin.write(value)
        process.stdin.flush()

    try:
        while time.monotonic() < deadline:
            ready, _, _ = select.select([process.stdout], [], [], 0.05)
            if ready:
                chunk = os.read(process.stdout.fileno(), 8192)
                if chunk:
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
                    output += chunk
                elif process.poll() is not None:
                    break
            if any(marker in output for marker in [b"Kernel panic", b"[gflux-monitor] panic:",
                                                   b"[gflux-oci] failed:"]):
                raise RuntimeError("guest failure")
            if stage == 0 and b"GF_BASH> " in output:
                send(b"test -t 0 && test -t 1 && printf 'OCI_TTY_READY\\n'\n")
                stage, output = 1, b""
            elif stage == 1 and b"\nOCI_TTY_READY" in output:
                if io_only:
                    send(b"IFS= read -r value; test \"$value\" = GFLUX_INPUT && printf 'OCI_JOB_OK\\n'; exit 9\nGFLUX_INPUT\n")
                    stage, output = 9, b""
                elif skip_runtime:
                    send(b"printf 'OCI_SLEEP_READY\\n'; /bin/sleep 30\n")
                    stage, output = 3, b""
                else:
                    send(b"/bin/runtime-check\n")
                    stage, output = 2, b""
            elif stage == 2 and b"[gflux-oci-runtime] passed:" in output:
                send(b"printf 'OCI_SLEEP_READY\\n'; /bin/sleep 30\n")
                stage, output = 3, b""
            elif stage == 3 and b"\nOCI_SLEEP_READY" in output:
                due, stage = time.monotonic() + 0.5, 4
            elif stage == 4 and time.monotonic() >= due:
                send(b"\x03")
                stage, output = 5, b""
            elif stage == 5 and b"GF_BASH> " in output:
                send(b"printf 'OCI_STOP_READY\\n'; /bin/sleep 30\n")
                stage, output = 6, b""
            elif stage == 6 and b"\nOCI_STOP_READY" in output:
                due, stage = time.monotonic() + 0.5, 7
            elif stage == 7 and time.monotonic() >= due:
                send(b"\x1a")
                stage, output = 8, b""
            elif stage == 8 and b"Stopped" in output and b"GF_BASH> " in output:
                send(b"jobs; kill -TERM %+; kill -CONT %+; wait; printf 'OCI_JOB_OK\\n'; exit 9\n")
                stage, output = 9, b""
            if process.poll() is not None:
                break
        code = process.wait(timeout=2)
        if stage != 9 or b"\nOCI_JOB_OK" not in output or code != 9:
            raise RuntimeError(f"OCI terminal test incomplete: stage={stage} status={code}")
        if io_only:
            print("OCI bash console I/O passed: tty=1 read=1 write=1 exit_status=9")
        else:
            print(f"OCI bash terminal passed: dynamic_runtime={'skipped' if skip_runtime else '1'} sigint=1 stop_job=1 exit_status=9")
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
