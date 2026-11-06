#!/usr/bin/env python3
"""Reject changed workloads and regressions while reporting baseline limits."""
import csv
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("parity", ROOT / "tests/integration/compare-ltp-kernels.py")
PARITY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PARITY)


class Parity(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="gflux-ltp-parity-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def lane(self, name, status="PASS", sha="a" * 64):
        directory = self.root / name
        directory.mkdir()
        metadata = dict(backend="linux", harness_sha256="b" * 64, artifacts={}, cases=[
            dict(suite="syscalls", tag="futex_wait01", argv=["futex_wait01"], sha256=sha)
        ])
        (directory / "metadata.json").write_text(json.dumps(metadata))
        (directory / "case.log").write_text("TPASS: completed\n" if status == "PASS" else "TCONF: unavailable\n")
        with (directory / "results.tsv").open("w") as stream:
            writer = csv.DictWriter(stream, fieldnames=["suite", "tag", "status", "exit", "log",
                                                       "passed", "failed", "broken", "skipped", "warnings"], delimiter="\t")
            writer.writeheader()
            writer.writerow(dict(suite="syscalls", tag="futex_wait01", status=status,
                                 exit=0 if status == "PASS" else 32, log="case.log", passed=1,
                                 failed=0, broken=0, skipped=int(status == "SKIP"), warnings=0))
        return directory

    def test_full_pass_requires_same_workload_and_real_log(self):
        baseline = self.lane("baseline")
        candidate = self.lane("candidate")
        report = PARITY.compare(baseline, candidate, ["futex_wait01"])
        self.assertTrue(report["parity"] and report["all_passed"])
        (candidate / "case.log").write_text("")
        with self.assertRaisesRegex(ValueError, "successful raw LTP"):
            PARITY.compare(baseline, candidate)

    def test_skip_is_a_regression_from_pass(self):
        report = PARITY.compare(self.lane("baseline"), self.lane("candidate", "SKIP"))
        self.assertFalse(report["parity"])

    def test_identical_skip_is_a_limit_and_cannot_meet_required_pass(self):
        baseline = self.lane("baseline", "SKIP")
        candidate = self.lane("candidate", "SKIP")
        report = PARITY.compare(baseline, candidate)
        self.assertTrue(report["parity"])
        self.assertFalse(report["all_passed"])
        self.assertFalse(PARITY.compare(baseline, candidate, ["futex_wait01"])["parity"])

    def test_changed_binary_is_not_comparable(self):
        with self.assertRaisesRegex(ValueError, "binary/argv"):
            PARITY.compare(self.lane("baseline"), self.lane("candidate", sha="c" * 64))

    def test_kernel_warning_rejects_successful_application(self):
        baseline = self.lane("baseline")
        candidate = self.lane("candidate")
        (candidate / "case.boot.log").write_text("WARNING: kernel/workqueue.c:5851\n")
        with self.assertRaisesRegex(ValueError, "unclean kernel"):
            PARITY.compare(baseline, candidate)


if __name__ == "__main__":
    unittest.main()
