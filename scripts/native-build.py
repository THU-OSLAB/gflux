#!/usr/bin/env python3
"""Migrate a pre-unification output config, then enter the native build."""
import argparse
import os
from pathlib import Path
import re


def migrate_config(build):
    config = build / "kernel/.config"
    if not config.is_file():
        return
    original = config.read_text()
    if not re.search(r"\bCONFIG_FLUX(?:_|\b)", original) and "CONFIG_GFLUX_LINUX66_COMPAT" not in original:
        return
    updated = original.replace("CONFIG_FLUX_", "CONFIG_GFLUX_")
    updated = re.sub(r"\bCONFIG_FLUX\b", "CONFIG_GFLUX_HOST", updated)
    updated = updated.replace("CONFIG_GFLUX_LINUX66_COMPAT", "CONFIG_GFLUX_NATIVE_FULL")
    if "CONFIG_GFLUX=y\n" not in updated:
        updated += "\nCONFIG_GFLUX=y\n"
    temporary = config.with_name(".config.gflux-migration")
    temporary.write_text(updated)
    temporary.chmod(config.stat().st_mode & 0o777)
    temporary.replace(config)
    print(f"Migrated host configuration to ARCH=gflux: {config}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command
    if command[:1] == ["--"]:
        command = command[1:]
    if not command:
        parser.error("a build command is required")
    migrate_config(args.build_dir.resolve())
    os.execvp(command[0], command)


if __name__ == "__main__":
    main()
