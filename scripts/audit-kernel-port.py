#!/usr/bin/env python3
"""Compare effective gFlux patch profiles with a pristine new Linux release.

Only the output directory is modified. Clean three-way merges are candidates,
not semantic proof that a hook remains valid on the new kernel.
"""
import argparse
import difflib
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
SPEC = importlib.util.spec_from_file_location("linux_patches", ROOT / "scripts/linux-patches.py")
PATCHES = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PATCHES)


def git_output(repository, arguments):
    result = PATCHES.git(arguments, repository)
    if result.returncode:
        raise ValueError(result.stderr.decode().strip())
    return result.stdout


def git_tree(repository, reference):
    data = git_output(repository, ["ls-tree", "-r", "-z", reference])
    entries = {}
    for row in data.split(b"\0"):
        if row:
            metadata, name = row.split(b"\t", 1)
            mode, kind, oid = metadata.decode().split()
            if kind == "blob":
                entries[name.decode()] = (mode, oid)
    return entries


def git_blob(repository, reference, name):
    return git_output(repository, ["show", f"{reference}:{name}"])


def family(source):
    values = {}
    for line in (source / "Makefile").read_text().splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            if key.strip() in ("VERSION", "PATCHLEVEL"):
                values[key.strip()] = int(value.strip())
        if len(values) == 2:
            return f"{values['VERSION']}.{values['PATCHLEVEL']}"
    raise ValueError(f"cannot identify Linux source version: {source}")


def ignored_rename(name, before, after):
    # The historical LKL -> Flux text substitution also renamed unrelated
    # CLKL/BLKL hardware register identifiers. They are not gFlux integration.
    return (name.startswith(("drivers/", "sound/")) and
            before.replace(b"LKL_", b"FLUX_").replace(b"lkl_", b"flux_") == after)


def compare(args, profile, old, inherited):
    directory = args.patches / profile
    series = PATCHES.Series(directory)
    current = git_tree(ROOT, args.gflux_ref + ":guest/linux")
    snapshot = {name: (git_blob(ROOT, args.gflux_ref, "linux/" + name),
                       int(current[name][0], 8), 0, 0) for name in series.paths}
    state, alternative = series.state(snapshot)
    if state != "base":
        raise ValueError("audit requires an unpatched old source baseline")
    paths = sorted(set(inherited) | set(series.paths))
    output = args.output / profile
    output.mkdir(parents=True, exist_ok=True)
    entries = []
    candidate = []
    for name in paths:
        effective = alternative[name][0] if name in alternative else git_blob(ROOT, args.gflux_ref, "linux/" + name)
        if name.startswith("Documentation/") or name == "GFLUX_BASELINE.md":
            entries.append({"path": name, "status": "excluded-metadata-or-rename"})
            continue
        if name not in old:
            entries.append({"path": name, "status": "owned-addon"})
            continue
        before = git_blob(args.old_upstream, args.old_ref, name)
        if effective == before:
            continue
        if name.startswith(("Documentation/", "MAINTAINERS")) or name.endswith(".gitignore") or ignored_rename(name, before, effective):
            entries.append({"path": name, "status": "excluded-metadata-or-rename"})
            continue
        target = args.new_source / name
        if not target.is_file():
            entries.append({"path": name, "status": "missing-or-moved"})
            continue
        current = target.read_bytes()
        with tempfile.TemporaryDirectory(prefix="gflux-port-merge-") as temporary:
            scratch = Path(temporary)
            for label, data in (("new", current), ("base", before), ("gflux", effective)):
                (scratch / label).write_bytes(data)
            result = subprocess.run(["git", "merge-file", "-p", "--diff3", "-L", "new-upstream",
                                     "-L", args.old_ref, "-L", "gflux-" + profile,
                                     str(scratch / "new"), str(scratch / "base"), str(scratch / "gflux")],
                                    capture_output=True)
        if result.returncode < 0 or result.returncode > 127:
            raise ValueError(result.stderr.decode())
        status = "conflict" if result.returncode else "clean"
        if result.returncode == 0 and result.stdout == current:
            status = "unchanged"
        if status == "conflict":
            conflict = output / "conflicts" / name
            conflict.parent.mkdir(parents=True, exist_ok=True)
            conflict.write_bytes(result.stdout)
        elif status == "clean":
            candidate.extend(difflib.unified_diff(current.decode().splitlines(True),
                                                  result.stdout.decode().splitlines(True),
                                                  fromfile="a/" + name, tofile="b/" + name))
        entries.append({"path": name, "status": status})
    (output / "candidate.patch").write_text("".join(candidate))
    report = {"profile": profile, "old_ref": args.old_ref, "old_family": args.old_ref.removeprefix("v"),
              "gflux_ref": args.gflux_ref,
              "new_family": family(args.new_source), "files": entries}
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    counts = {status: sum(entry["status"] == status for entry in entries)
              for status in sorted({entry["status"] for entry in entries})}
    print(profile + ": " + json.dumps(counts), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--old-upstream", type=Path, required=True)
    parser.add_argument("--old-ref", default="v7.2")
    parser.add_argument("--gflux-ref", help="gFlux commit containing the old Linux baseline")
    parser.add_argument("--new-source", type=Path, required=True)
    parser.add_argument("--patches", type=Path, default=ROOT / "guest/patches")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    for name in ("old_upstream", "new_source", "patches"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    args.output = args.output.resolve()
    if args.output == args.new_source or args.output.is_relative_to(args.new_source):
        parser.error("output must be outside the new source tree")
    if args.gflux_ref is None:
        args.gflux_ref = json.loads((args.patches / "baseline.json").read_text())["gflux_commit"]
    old = git_tree(args.old_upstream, args.old_ref)
    inherited = []
    for name, (mode, oid) in git_tree(ROOT, args.gflux_ref + ":guest/linux").items():
        if not name.startswith("arch/gflux/") and old.get(name) != (mode, oid):
            inherited.append(name)
    for profile in ("uos", "linux"):
        compare(args, profile, old, inherited)


if __name__ == "__main__":
    main()
