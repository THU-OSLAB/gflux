#!/usr/bin/env python3
"""Kernel selection must never share writable source or build state."""
import os
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from kernel_layout import Layout


class KernelLayout(unittest.TestCase):
    def test_both_sources_use_one_arch_and_separate_patches_and_outputs(self):
        old, new = (Layout(ROOT, version) for version in ("6.6", "7.2"))
        old.validate_source()
        new.validate_source()
        self.assertEqual(old.arch, new.arch)
        self.assertNotEqual(old.source, new.source)
        self.assertNotEqual(old.build, new.build)
        self.assertNotEqual(old.patch_dir("linux"), new.patch_dir("linux"))
        self.assertEqual(os.readlink(old.source / "arch/gflux"), "../../arch/gflux")
        self.assertEqual(os.readlink(new.source / "arch/gflux"), "../../arch/gflux")

    def test_make_selects_source_version_without_kernel_config_selectors(self):
        environment = {key: value for key, value in os.environ.items()
                       if not key.startswith(("GFLUX_", "FLUX_", "CONFIG_"))
                       and key not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "BUILD_DIR", "OUTPUT")}
        for version in ("6.6", "7.2"):
            result = subprocess.run(["make", "-s", "backend-info", "GFLUX_BACKEND=linux",
                                     "KERNEL_VERSION=" + version], cwd=ROOT,
                                    capture_output=True, text=True, env=environment)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(str(Layout(ROOT, version).source), result.stdout)
            self.assertIn(f"/build/{version}/x86-kmod", result.stdout)
        result = subprocess.run(["make", "-s", "backend-info", "KERNEL_VERSION=7.3"],
                                cwd=ROOT, capture_output=True, text=True, env=environment)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("KERNEL_VERSION must be", result.stderr)


if __name__ == "__main__":
    unittest.main()
