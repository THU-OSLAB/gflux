#!/usr/bin/env python3
"""Verify independent non-terminal stdin/stdout/stderr over virtio-console."""
import subprocess
import sys
import os
import signal

def main():
    command = sys.argv[1:]
    if command[:1] == ["--"]:
        command = command[1:]
    if not command:
        raise SystemExit("usage: test-oci-stdio.py -- VM_RUNNER [ARGS...]")
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, start_new_session=True)
    try:
        stdout, stderr = process.communicate(b"hello\n", timeout=60)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGTERM)
        try:
            process.communicate(timeout=8)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.communicate()
        raise RuntimeError("OCI stdio test timed out")
    if process.returncode != 7 or stdout != b"OUT:hello\n" or stderr != b"ERR\n":
        raise RuntimeError(f"OCI stdio mismatch: status={process.returncode} stdout={stdout!r} stderr={stderr!r}")
    print("OCI non-terminal stdio passed: stdin=1 stdout=1 stderr=1 eof=1 exit_status=7")

if __name__ == "__main__":
    main()
