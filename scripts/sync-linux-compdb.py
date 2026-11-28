#!/usr/bin/env python3
"""Import an existing remote Kbuild compilation database for local browsing.

Never compiles. Use one completed R3 configuration; do not mix MPK/UP outputs.
The upstream generator reads real .cmd files on the build host. Generated
headers/sources are mirrored separately, and paths are rebased to this checkout.
"""
import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess


def rebase(value, remote_root, remote_build, local_root, local_build):
    # The output tree is usually inside the repo; replace the longer prefix first.
    for source, target in sorted(
        [(remote_build, local_build), (remote_root, local_root)],
        key=lambda pair: len(pair[0]), reverse=True,
    ):
        if source in value:
            return value.replace(source, target)
    return value


def convert(entries, remote_root, remote_build, local_root, local_build):
    def mapped(value):
        return rebase(value, remote_root, remote_build, local_root, local_build)

    result = []
    for entry in entries:
        arguments = entry.get("arguments")
        if arguments is None:
            arguments = shlex.split(entry["command"])
        result.append({
            "directory": mapped(entry["directory"]),
            "file": mapped(entry["file"]),
            "arguments": [mapped(arg) for arg in arguments],
        })
    return sorted(result, key=lambda entry: (entry["file"], entry["arguments"]))


def run(*args):
    subprocess.run(args, check=True)


def main():
    root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel-version", choices=("6.6", "7.2"), default=os.environ.get("KERNEL_VERSION", "7.2"))
    parser.add_argument("--host", default="oslab-xeon-5418")
    parser.add_argument("--remote-root", required=True)
    parser.add_argument("--remote-build", required=True,
                        help="absolute, completed R3 O= directory on the build host")
    parser.add_argument("--local-build", type=Path, default=root / "build/r3-index")
    parser.add_argument("--output", type=Path, default=root / "compile_commands.json")
    args = parser.parse_args()
    for path in (args.remote_root, args.remote_build):
        if not path.startswith("/") or path == "/":
            parser.error("remote paths must be absolute and non-root")
    remote_root = args.remote_root.rstrip("/")
    remote_build = args.remote_build.rstrip("/")
    local_build = args.local_build.resolve()
    output = args.output.resolve()
    local_build.mkdir(parents=True, exist_ok=True)
    output.parent.mkdir(parents=True, exist_ok=True)
    generator = remote_root + "/kernel/linux-" + args.kernel_version + "/scripts/clang-tools/gen_compile_commands.py"
    remote_database = remote_build + "/compile_commands.json"
    # Refuse an unbuilt configuration instead of publishing an empty database.
    remote_command = (
        "cd " + shlex.quote(remote_build) +
        " && test -s " + shlex.quote(remote_build + "/vmlinux") +
        " && " + shlex.join([
            "python3", generator, "-d", remote_build, "-a", "/usr/bin/ar",
            "-o", remote_database, remote_build + "/vmlinux.a",
        ])
    )
    run("ssh", args.host, remote_command)
    raw = local_build / "compile_commands.remote.json"
    run("rsync", "-a", "--protect-args",
        args.host + ":" + remote_database, str(raw))
    # No objects, ELF, rootfs, private state or host-specific symlinks are copied.
    # No --delete: this is an indexing mirror, never a build or cleanup target.
    run("rsync", "-a", "--no-links", "--protect-args", "--prune-empty-dirs",
        "--include=*/", "--include=*.h", "--include=*.inc", "--include=*.c",
        "--include=*.S", "--exclude=*",
        args.host + ":" + remote_build + "/", str(local_build) + "/")
    entries = convert(json.loads(raw.read_text()), remote_root, remote_build,
                      str(root), str(local_build))
    if not entries:
        raise SystemExit("remote build produced no compilation entries")
    missing = [entry["file"] for entry in entries if not Path(entry["file"]).is_file()]
    if missing:
        raise SystemExit("index sources missing locally: " + ", ".join(missing[:10]))
    for entry in entries:
        # Relative -o and dependency paths are interpreted from this directory.
        (Path(entry["directory"]) / "arch/gflux").mkdir(parents=True, exist_ok=True)
    temporary = output.with_suffix(output.suffix + ".tmp")
    temporary.write_text(json.dumps(entries, indent=2) + "\n")
    os.replace(temporary, output)
    metadata = {
        "host": args.host, "remote_root": remote_root, "remote_build": remote_build,
        "local_build": str(local_build), "entries": len(entries),
    }
    (local_build / "index-source.json").write_text(json.dumps(metadata, indent=2) + "\n")
    print(f"Indexed {len(entries)} real build commands: {output}")
    print(f"Generated headers/sources: {local_build} (no local compilation)")


if __name__ == "__main__":
    main()
