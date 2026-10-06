#!/usr/bin/env python3
"""Exercise the prepared playground through a real PTY, without local builds.

Run on 5418 after scripts/playground.sh --prepare. No reference rootfs is
modified; the small persistence marker lives only in the playground's /work.
"""
import argparse
import errno
import fcntl
import os
from pathlib import Path
import re
import select
import signal
import struct
import subprocess
import termios
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--root", type=Path, default=Path("/home/tiankaifu/gflux-playground"))
args = parser.parse_args()
root = args.root.resolve(strict=True)
script = root / "repo/scripts/playground.sh"
output = root / "state/verification"
output.mkdir(exist_ok=True)


def controlling_terminal():
    os.setsid()
    fcntl.ioctl(0, termios.TIOCSCTTY, 0)


def run_case(name, command):
    master, slave = os.openpty()
    original = termios.tcgetattr(slave)
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 32, 100, 0, 0))
    captured = bytearray()
    sent = False
    process = subprocess.Popen(
        [str(script), "--on-host", "--no-build"], stdin=slave, stdout=slave,
        stderr=slave, preexec_fn=controlling_terminal,
        env={**os.environ, "GFLUX_PLAYGROUND_DIR": str(args.root)})
    try:
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            if select.select([master], [], [], 0.05)[0]:
                try:
                    data = os.read(master, 65536)
                except OSError as error:
                    if error.errno != errno.EIO:
                        raise
                    data = b""
                captured.extend(data)
            if not sent and b"gflux-playground:/work# " in captured:
                os.write(master, command.encode())
                sent = True
            if process.poll() is not None:
                break
        if process.poll() is None:
            raise RuntimeError(f"{name}: timed out waiting for playground")
        if process.returncode != 0 or not sent:
            raise RuntimeError(f"{name}: shell exit={process.returncode}, prompt_seen={sent}")
        if not re.search(rb"(?:^|[\r\n])PLAYGROUND_OK(?:[\r\n]|$)", captured):
            raise RuntimeError(f"{name}: guest command did not complete")
        runtime = str(args.root / "run").encode()
        for label, prefix in [(b"OCI control ", b"gflux-oci-"),
                              (b"hostfs runtime ", b"gflux-hostfs-")]:
            if label + runtime + b"/" + prefix not in captured:
                raise RuntimeError(f"{name}: runtime files escaped the home playground")
        if termios.tcgetattr(slave) != original:
            raise RuntimeError(f"{name}: host terminal settings were not restored")
    finally:
        (output / f"{name}.log").write_bytes(captured)
        if process.poll() is None:
            process.send_signal(signal.SIGTERM)
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        os.close(master)
        os.close(slave)
    print(f"playground PTY check passed: {name}")


run_case("bash", "test -t 0 && test -t 1 && printf 'persisted\\n' > /work/.playground-smoke && "
         "test \"$(cat /work/.playground-smoke)\" = persisted && "
         "ls /bin >/dev/null && printf 'pipe\\n' | grep -q pipe && "
         "printf '\\nPLAYGROUND_OK\\n'; exit\n")
run_case("reentry", "test \"$(cat /work/.playground-smoke)\" = persisted && "
         "printf '\\nPLAYGROUND_OK\\n'; exit\n")
print(f"Playground evidence: {output}")
