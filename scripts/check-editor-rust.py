#!/usr/bin/env python3
"""Stream Cargo diagnostics for host code and the bare-metal R0 binary."""
from pathlib import Path
import subprocess


def main():
    root = Path(__file__).resolve().parent.parent
    commands = [
        ["cargo", "check", "--workspace", "--all-targets", "--message-format=json"],
        ["cargo", "check", "-p", "gflux-backend-monitor", "--bin", "gflux-backend-monitor",
         "--target", "x86_64-unknown-none", "--message-format=json"],
    ]
    failed = False
    for command in commands:
        # Keep stdout as Cargo JSON for rust-analyzer; progress goes to stderr.
        failed |= subprocess.run(command, cwd=root).returncode != 0
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
