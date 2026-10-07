#!/usr/bin/env python3
"""Plot audited motivation, R3 residency and R0 rendezvous experiments."""
import argparse
import json
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("root", type=Path)
args = parser.parse_args()
root = args.root.resolve(strict=True)
motivation = json.loads((root / "results/locks-baseline/results.json").read_text())
cells = json.loads((root / "results/scalability/results.json").read_text())
assert len(motivation) == 10 and len(cells) == 40
assert all(r["status"] == "PASS" for r in motivation + cells)
by_id = {r["mode"]: r for r in cells}

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
plt.rcParams.update({"font.family": "DejaVu Sans", "font.size": 11,
                     "svg.fonttype": "none", "pdf.fonttype": 42,
                     "hatch.linewidth": .5})
out = root / "figures"
out.mkdir(exist_ok=True)
colors = {"baseline": "#E08054", "proposed": "#4FA58C"}


def save(fig, name):
    fig.tight_layout(pad=.7)
    for extension in ("png", "svg", "pdf"):
        fig.savefig(out / f"{name}.{extension}", dpi=300)
    plt.close(fig)


def style(ax, ticks):
    ax.set_xticks(ticks)
    ax.grid(axis="y", color="#dddddd", linestyle="--", linewidth=.6)
    ax.set_axisbelow(True)


counts = (1, 2, 4, 8, 15)
fig, ax = plt.subplots(figsize=(5.5, 3.1))
for mode, label, color, marker in (("threads", "Shared mm", colors["baseline"], "o"),
                                  ("processes", "Independent mms", "#8E7DBE", "s")):
    rows = sorted((r for r in motivation if r["mode"] == mode), key=lambda r: r["workers"])
    rates = [int(r["summary"]["calls"]) / int(r["summary"]["elapsed_ticks"]) for r in rows]
    ax.plot(counts, [r / rates[0] for r in rates], marker=marker, color=color, label=label)
ax.plot(counts, counts, color="#999999", linestyle=":", label="Linear reference")
style(ax, counts)
ax.set_xlabel("R3 workers")
ax.set_ylabel("Throughput / one worker")
ax.set_ylim(bottom=0)
ax.legend(frameon=False, fontsize=9)
save(fig, "motivation-mm-scalability")

fig, axes = plt.subplots(1, 2, figsize=(9.2, 3.0), sharey=True)
for ax, mode, title in zip(axes, ("parked", "busy"), ("Parked sharers", "Busy sharers")):
    for variant, label, color, marker in (("baseline", "Baseline", colors["baseline"], "o"),
                                         ("lazy-only", "R3 dormant roots", colors["proposed"], "s")):
        values = [int(by_id[f"{variant}-{mode}-{n}"]["summary"]["median"]) / 1000 for n in counts]
        ax.plot(counts, values, color=color, marker=marker, label=label)
    style(ax, counts)
    ax.set_xlabel("R3 workers")
    ax.set_title(title, fontsize=11)
    ax.set_ylim(bottom=0)
axes[0].set_ylabel("mprotect median (1000 TSC ticks)")
axes[0].set_ylim(0, 21)
axes[1].legend(frameon=False, fontsize=9)
save(fig, "r3-dormant-root-ablation")

groups = (1, 2, 4, 7)
reference = by_id["baseline-groups-1"]["summary"]
reference_rate = int(reference["calls"]) / int(reference["elapsed_ticks"])
fig, ax = plt.subplots(figsize=(5.5, 3.1))
for variant, label, color, marker in (("baseline", "Global coordinator", colors["baseline"], "o"),
                                     ("mask-only", "R0 target reservations", colors["proposed"], "s")):
    values = []
    for n in groups:
        row = by_id[f"{variant}-groups-{n}"]["summary"]
        values.append(int(row["calls"]) / int(row["elapsed_ticks"]) / reference_rate)
    ax.plot(groups, values, color=color, marker=marker, label=label)
ax.plot(groups, groups, color="#999999", linestyle=":", label="Linear reference")
style(ax, groups)
ax.set_xlabel("Independent mm groups (2 mutators each)")
ax.set_ylabel("Throughput / baseline one group")
ax.set_ylim(bottom=0)
ax.legend(frameon=False, fontsize=9)
save(fig, "r0-target-reservation-scalability")

fig, axes = plt.subplots(1, 2, figsize=(8.5, 2.9), sharey=True)
diagnostic_counts = (1, 4, 15)
for ax, mode in zip(axes, ("parked", "busy")):
    for offset, variant, label, color, hatch in ((-.14, "probe-base", "Baseline", colors["baseline"], "xx"),
                                               (.14, "probe-final", "Combined", colors["proposed"], "//")):
        values = []
        for n in diagnostic_counts:
            row = by_id[f"{variant}-{mode}-{n}"]["summary"]
            assert row["counted"] == "1"
            values.append(int(row["tlb_ipis"]) / int(row["calls"]))
        ax.bar([i + offset for i in range(3)], values, width=.27,
               color=color, edgecolor="#333333", linewidth=.6, hatch=hatch, label=label)
    ax.set_xticks(range(3), diagnostic_counts)
    ax.set_title("Parked sharers" if mode == "parked" else "Busy sharers", fontsize=11)
    ax.set_xlabel("R3 workers")
    ax.grid(axis="y", color="#dddddd", linestyle="--", linewidth=.6)
    ax.set_axisbelow(True)
axes[0].set_ylabel("Delivered TLB IPIs / operation")
axes[1].legend(frameon=False, fontsize=9)
save(fig, "tlb-ipi-accounting")

apps_path = root / "apps-summary.json"
if apps_path.exists():
    apps = {(r["case"], r["variant"]): r["elapsed_ns"] for r in json.loads(apps_path.read_text())}
    workloads = ("fluidanimate", "dedup", "freqmine", "canneal", "xsbench", "gups", "streamcluster")
    assert len(apps) == 14
    fig, ax = plt.subplots(figsize=(8.8, 2.9))
    for offset, variant, label, color, hatch in ((-.14, "baseline", "Baseline", colors["baseline"], "xx"),
                                               (.14, "final", "Combined", colors["proposed"], "//")):
        ax.bar([i + offset for i in range(7)], [apps[c, variant] / apps[c, "baseline"] for c in workloads],
               width=.27, color=color, edgecolor="#333333", linewidth=.6, hatch=hatch, label=label)
    ax.set_xticks(range(7), workloads)
    ax.axhline(1, color="#777777", linestyle="--", linewidth=.7)
    ax.set_ylabel("Normalized elapsed time")
    ax.legend(frameon=False, ncol=2, loc="upper center", bbox_to_anchor=(.5, 1.18))
    ax.set_ylim(bottom=0)
    save(fig, "tlb-memory-applications")

allocator_path = root / "results/allocator/results.json"
if allocator_path.exists():
    allocator = {r["mode"]: r for r in json.loads(allocator_path.read_text())}
    assert len(allocator) == 12 and all(r["status"] == "PASS" for r in allocator.values())
    fig, axes = plt.subplots(1, 2, figsize=(8.8, 3.1),
                             gridspec_kw={"width_ratios": [2, 1]})
    for variant, label, color, marker in (("baseline", "Baseline", colors["baseline"], "o"),
                                         ("final", "Combined", colors["proposed"], "s")):
        values = [allocator[f"{variant}-larson-{n}"]["summary"]["operations_per_second"] / 1e6
                  for n in counts]
        axes[0].plot(counts, values, color=color, marker=marker, label=label)
    style(axes[0], counts)
    axes[0].set_xlabel("Larson threads / R3 CPUs")
    axes[0].set_ylabel("Allocation throughput (million ops/s)")
    axes[0].set_ylim(bottom=0)
    axes[0].legend(frameon=False, fontsize=10)
    baseline = allocator["baseline-malloc-large"]["summary"]["value"]
    for position, variant, label, color, hatch in ((0, "baseline", "Baseline", colors["baseline"], "xx"),
                                                  (1, "final", "Combined", colors["proposed"], "//")):
        axes[1].bar(position, allocator[f"{variant}-malloc-large"]["summary"]["value"] / baseline,
                    width=.55, color=color, edgecolor="#333333", linewidth=.6, hatch=hatch)
    axes[1].set_xticks((0, 1), ("Baseline", "Combined"))
    axes[1].set_title("malloc-large", fontsize=12)
    axes[1].set_ylabel("Normalized elapsed time")
    axes[1].set_ylim(bottom=0)
    axes[1].grid(axis="y", color="#dddddd", linestyle="--", linewidth=.6)
    axes[1].set_axisbelow(True)
    save(fig, "tlb-allocator-workloads")

print("Saved audited figures to", out)
