#!/usr/bin/env python3
"""Compare measured kernel lanes without counting skips or broken cases as passes."""
import argparse
from collections import Counter
import csv
import json
from pathlib import Path
import re


SEVERE = {"KERNEL_FAILURE", "BACKEND_FAILURE", "TIMEOUT"}


def read_lane(directory):
    metadata = json.loads((directory / "metadata.json").read_text())
    with (directory / "results.tsv").open() as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    keys = [(row["suite"], row["tag"]) for row in rows]
    if not rows or len(keys) != len(set(keys)):
        raise ValueError("results must be nonempty with unique suite/tag rows")
    cases = {(case["suite"], case["tag"]): case for case in metadata["cases"]}
    if len(cases) != len(metadata["cases"]):
        raise ValueError("declared corpus has duplicate suite/tag rows")
    if set(keys) != cases.keys():
        raise ValueError("results do not cover the declared corpus")
    for row in rows:
        log = directory / row["log"]
        if not log.is_file():
            raise ValueError(f"missing raw log: {row['log']}")
        boot = log.with_suffix(".boot.log")
        if boot.is_file() and re.search(r"Kernel panic|\bBUG:|\bOops:|\bWARNING:|\[gflux-monitor\] panic:",
                                        boot.read_text(errors="replace")):
            raise ValueError(f"unclean kernel boot/runtime log: {row['tag']}")
        if row["status"] in {"PASS", "PASS_WITH_SKIPS"}:
            if int(row["exit"]) != 0 or "TPASS" not in log.read_text(errors="replace"):
                raise ValueError(f"pass has no successful raw LTP result: {row['tag']}")
    return metadata, {key: row for key, row in zip(keys, rows)}, cases


def compare(baseline, candidate, required=()):
    before, old_rows, old_cases = read_lane(baseline)
    after, new_rows, new_cases = read_lane(candidate)
    if old_cases.keys() != new_cases.keys():
        raise ValueError("test corpus differs")
    for key in old_cases:
        for field in ("argv", "sha256", "startup_delay_seconds"):
            default = 0 if field == "startup_delay_seconds" else None
            if old_cases[key].get(field, default) != new_cases[key].get(field, default):
                raise ValueError(f"test binary/argv/preparation differs: {key} {field}")
    for field in ("backend", "host_cpus", "backend_cpu", "timer_cpu", "vm_memory",
                  "external_timeout", "tmp_backend", "tmp_cache", "tmp_size",
                  "no_new_privileges", "guest_fs_setup", "harness_sha256",
                  "guest_fs_helper_sha256", "rootfs_mtab_link", "rootfs_support_sha256"):
        if before.get(field) != after.get(field):
            raise ValueError(f"execution contract differs: {field}")
    for name in ("env", "linux_backend", "init", "virtiofsd", "source_manifest"):
        left = before["artifacts"].get(name, {}).get("sha256")
        right = after["artifacts"].get(name, {}).get("sha256")
        if left != right:
            raise ValueError(f"controller/init/source artifact differs: {name}")
    if before.get("native_abi") != after.get("native_abi"):
        raise ValueError("native ABI capabilities differ")
    if before.get("runtime_sha256") != after.get("runtime_sha256"):
        raise ValueError("runtime SDK differs")
    regressions = []
    for key, old in old_rows.items():
        new = new_rows[key]
        if old["status"] in SEVERE:
            raise ValueError(f"baseline failed to execute: {key} {old['status']}")
        if (new["status"] in SEVERE or
                (old["status"] == "PASS" and new["status"] != "PASS") or
                (old["status"] == "PASS_WITH_SKIPS" and new["status"] not in {"PASS", "PASS_WITH_SKIPS"}) or
                (old["status"] != new["status"] and new["status"] not in {"PASS", "PASS_WITH_SKIPS"})):
            regressions.append(dict(suite=key[0], tag=key[1], before=old["status"], after=new["status"]))
        for field in ("failed", "broken", "warnings", "skipped"):
            a, b = old[field], new[field]
            if a.isdecimal() and b.isdecimal() and int(b) > int(a):
                regressions.append(dict(suite=key[0], tag=key[1], field=field, before=int(a), after=int(b)))
    for tag in required:
        matches = [row for row in new_rows.values() if row["tag"] == tag]
        if len(matches) != 1 or matches[0]["status"] != "PASS":
            regressions.append(dict(tag=tag, requirement="full PASS"))
    return dict(baseline=str(baseline), candidate=str(candidate), backend=after["backend"],
                cases=len(new_rows), verdicts=dict(Counter(row["status"] for row in new_rows.values())),
                all_passed=all(row["status"] == "PASS" for row in new_rows.values()),
                regressions=regressions, parity=not regressions)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--candidate", type=Path, required=True)
    parser.add_argument("--require-pass", action="append", default=[])
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        report = compare(args.baseline, args.candidate, args.require_pass)
    except (ValueError, KeyError) as error:
        parser.error(str(error))
    content = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.write_text(content)
    print(content, end="")
    return int(not report["parity"])


if __name__ == "__main__":
    raise SystemExit(main())
