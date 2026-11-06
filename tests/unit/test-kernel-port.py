#!/usr/bin/env python3
"""Exercise version-port classification without touching either input tree."""
import difflib
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
from types import SimpleNamespace
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("kernel_port", ROOT / "scripts/audit-kernel-port.py")
PORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PORT)


def git(directory, *args):
    return subprocess.check_output(["git", *args], cwd=directory)


def write(root, files):
    for name, contents in files.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents)


def commit(root):
    git(root, "init", "-q")
    git(root, "add", ".")
    git(root, "-c", "user.name=Port Test", "-c", "user.email=port@example.invalid",
        "commit", "-qm", "fixture")


class KernelPort(unittest.TestCase):
    def test_preserves_new_upstream_and_reports_unresolved_changes(self):
        with tempfile.TemporaryDirectory(prefix="gflux-port-test-") as temporary:
            folder = Path(temporary)
            upstream, gflux, newer = (folder / name for name in ("upstream", "gflux", "newer"))
            files = {
                "Makefile": "VERSION = 6\nPATCHLEVEL = 6\n",
                "kernel/demo.c": "prefix\noriginal\nsuffix\n",
                "mm/conflict.c": "original\n",
                "drivers/demo.c": "#define CLKL_MASK 1\n",
                "lib/raid6/demo.c": "original\n",
                "include/linux/profile.h": "#define FLAG 1\n",
            }
            write(upstream, files)
            commit(upstream)
            git(upstream, "tag", "v6.6")
            changed = dict(files)
            changed.update({"kernel/demo.c": "prefix\narchitecture_hook\noriginal\nsuffix\n",
                            "mm/conflict.c": "architecture_version\n",
                            "drivers/demo.c": "#define CFLUX_MASK 1\n",
                            "lib/raid6/demo.c": "architecture_version\n",
                            "include/linux/addon.h": "owned_header\n"})
            write(gflux / "linux", changed)
            commit(gflux)
            latest = dict(files)
            latest.update({"Makefile": "VERSION = 7\nPATCHLEVEL = 2\n",
                           "kernel/demo.c": "prefix\noriginal\nsuffix\nupstream_extension\n",
                           "mm/conflict.c": "upstream_version\n",
                           "include/linux/profile.h": "#define FLAG 2\n"})
            del latest["lib/raid6/demo.c"]
            write(newer, latest)
            before = {name: (newer / name).read_bytes() for name in latest}
            profile = folder / "patches/linux"
            profile.mkdir(parents=True)
            (profile / "series").write_text("profile.patch\n")
            (profile / "profile.patch").write_text("".join(difflib.unified_diff(
                files["include/linux/profile.h"].splitlines(True),
                latest["include/linux/profile.h"].splitlines(True),
                fromfile="a/include/linux/profile.h", tofile="b/include/linux/profile.h")))
            args = SimpleNamespace(old_upstream=upstream, old_ref="v6.6", gflux_ref="HEAD",
                                   new_source=newer, output=folder / "output", patches=folder / "patches")
            previous = PORT.ROOT
            try:
                PORT.ROOT = gflux
                PORT.compare(args, "linux", PORT.git_tree(upstream, "v6.6"),
                             [name for name in changed if changed[name] != files.get(name)])
            finally:
                PORT.ROOT = previous
            report = json.loads((args.output / "linux/report.json").read_text())
            status = {item["path"]: item["status"] for item in report["files"]}
            self.assertEqual(status["kernel/demo.c"], "clean")
            self.assertEqual(status["mm/conflict.c"], "conflict")
            self.assertEqual(status["drivers/demo.c"], "excluded-metadata-or-rename")
            self.assertEqual(status["lib/raid6/demo.c"], "missing-or-moved")
            self.assertEqual(status["include/linux/addon.h"], "owned-addon")
            self.assertEqual(status["include/linux/profile.h"], "unchanged")
            candidate = args.output / "linux/candidate.patch"
            self.assertIn("architecture_hook", candidate.read_text())
            self.assertNotIn("drivers/demo.c", candidate.read_text())
            subprocess.run(["git", "apply", "--check", str(candidate)], cwd=newer, check=True)
            self.assertEqual({name: (newer / name).read_bytes() for name in latest}, before)
            self.assertEqual(git(gflux, "status", "--porcelain"), b"")


if __name__ == "__main__":
    unittest.main()
