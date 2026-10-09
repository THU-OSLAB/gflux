#!/usr/bin/env python3
"""Audit completed target evidence before plotting the TLB scalability study."""
import argparse
import hashlib
import json
import re
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("root", type=Path)
root = parser.parse_args().root.resolve(strict=True)


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


images = {p.stem: digest(p) for p in (root / "images").glob("*.iso")}
base = json.loads((root / "metadata/base-source.json").read_text())
assert images["baseline"] == digest(Path(base["baseline_image_source"]))
manifest = {"base_commit": base["commit"], "image_sha256": images,
            "runs_per_application_variant": 1, "matrices": {}}
sizes = {"locks-baseline": 10, "scalability": 40, "smoke": 2,
         "regressions": 5, "extra-regressions": 7, "allocator": 12, "selftest": 1}
for name, size in sizes.items():
    result_file = root / "results" / name / "results.json"
    rows = json.loads(result_file.read_text())
    assert len(rows) == size, (name, len(rows))
    keys = {(r["variant"], r["mode"], r["workers"]) for r in rows}
    assert len(keys) == size
    for row in rows:
        assert row["status"] == "PASS"
        n = row["workers"]
        assert (row["outer_vcpus"], row["sidecar_vcpus"], row["backend_host_cpu"],
                row["allocated_host_cores"]) == (n + 1, 1, 0, n + 2)
        if "image_sha256" in row:
            assert row["image_sha256"] == images[row["variant"]]
        directory = Path(row["directory"])
        command = json.loads((directory / "command.json").read_text())
        assert int(command[command.index("--cpus") + 1]) == n + 1
        host_cpus = command[command.index("--host-cpus") + 1].split(",")
        assert len(host_cpus) == len(set(host_cpus)) == n + 1 and "0" not in host_cpus
        boot = (directory / "boot.log").read_text(errors="replace")
        assert sorted(map(int, re.findall(r"Linux (?:CPU|worker) handoff: vcpu=(\d+)", boot))) == list(range(1, n + 1))
        assert "bytes=17179869184 " in boot
        assert (directory / "stdout.log").exists()
        assert (directory / "config.json").exists()
    frequency = json.loads((result_file.parent / "frequency-restored.json").read_text())
    assert all(r["expected"] == r["restored"] for r in frequency)
    manifest["matrices"][name] = {"cells": size, "result_sha256": digest(result_file)}

apps_file = root / "app-results.json"
apps = json.loads(apps_file.read_text())
assert len(apps) == 14
assert len({(r["case"], r["variant"]) for r in apps}) == 14
assert all(r["status"] == "PASS" and r["exit_code"] == 0 and r["rep"] == 1 for r in apps)
paired = {}
for row in apps:
    launch = json.loads(Path(row["launch_path"]).read_text())
    command = launch["command"]
    assert command[command.index("--cpus") + 1] == "16"
    assert command[command.index("--memory") + 1] == "32G"
    assert command[command.index("--backend-cpu") + 1] == "0"
    assert command[command.index("--host-cpus") + 1] == "3,2,4,5,6,7,8,9,10,11,12,13,14,15,16,17"
    assert launch.get("r3_ram_allocation_bytes", launch.get("r3_ram_lease_bytes")) == 17179869184
    assert launch["files"]["IMAGE"]["sha256"] == images[row["variant"]]
    paired.setdefault(row["case"], []).append(launch)
for pair in paired.values():
    assert len(pair) == 2
    for key in ("benchmark_command", "profile_sha256", "command_map_sha256",
                "timer_sha256", "benchmark_sha256"):
        assert pair[0][key] == pair[1][key]
app_freq = json.loads((root / "metadata/apps-frequency-restored.json").read_text())
assert all(r["expected"] == r["restored"] for r in app_freq)
manifest["applications"] = {"cells": 14, "result_sha256": digest(apps_file),
                            "r3_cpus": 15, "sidecar_cpus": 1, "backend_host_cpus": 1}

boot_row = json.loads((root / "results/selftest/results.json").read_text())[0]
boot = (Path(boot_row["directory"]) / "boot.log").read_text(errors="replace")
markers = ("gflux native PCID test passed:", "gflux private PCID fence passed:",
           "gflux kernel PCID test passed:", "gflux Linux SMP TLB test passed:",
           "gflux kernel SMP TLB test passed:", "gflux lazy SMP TLB test passed:",
           "gflux lazy root return passed:", "gflux native PT lifecycle test passed:",
           "gflux direct fault test passed:", "gflux rseq work:")
assert all(m in boot for m in markers)
assert "lazy_pairs=32 mm_switches=64" in boot
assert "remote_ipis=0" in next(l for l in boot.splitlines() if "gflux lazy SMP TLB test passed:" in l)
manifest["boot_selftest_markers"] = list(markers)
manifest["successful_vm_cells"] = sum(sizes.values()) + 14
assert (root / "metadata/make-check.exit").read_text().strip() == "0"
manifest["make_check"] = "PASS"
(root / "audit.json").write_text(json.dumps(manifest, indent=2) + "\n")
print("PASS:", manifest["successful_vm_cells"], "cells; identical paired core budgets; image hashes; restored frequencies; boot tests")
