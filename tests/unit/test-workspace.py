#!/usr/bin/env python3
"""Keep production crate dependencies aligned with component ownership."""
import json
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[2]


class Workspace(unittest.TestCase):
    def test_components_depend_on_contracts_not_each_other(self):
        result = subprocess.run(
            ["cargo", "metadata", "--format-version", "1", "--no-deps"],
            cwd=ROOT, capture_output=True, text=True, check=True)
        packages = {item["name"]: item for item in json.loads(result.stdout)["packages"]}
        expected = {
            "gflux-abi": "abi",
            "gflux-manager": "manager",
            "gflux-manager-host": "manager/crates/host",
            "gflux-manager-vm": "manager/crates/vm",
            "gflux-init": "flux/init",
            "gflux-backend-linux": "gr0/linux",
            "gflux-backend-monitor": "gr0/uos",
        }
        self.assertEqual(set(packages), set(expected))
        for name, relative in expected.items():
            with self.subTest(component=name):
                package = packages[name]
                self.assertEqual(Path(package["manifest_path"]), ROOT / relative / "Cargo.toml")
                internal = {dependency["name"] for dependency in package["dependencies"]
                            if dependency.get("path") and dependency["kind"] != "dev"}
                contracts = {
                    "gflux-abi": set(),
                    "gflux-manager": {"gflux-abi", "gflux-manager-host", "gflux-manager-vm"},
                    "gflux-manager-vm": {"gflux-manager-host"},
                }
                self.assertEqual(internal, contracts.get(name, {"gflux-abi"}))

    def test_source_layout_has_shared_arch_and_parallel_backends(self):
        for old in ("gflux-env", "gflux-r0", "gflux-r3", "gflux-runtime"):
            self.assertFalse((ROOT / old).exists(), old)
        self.assertEqual({path.name for path in (ROOT / "gr0").iterdir()}, {"linux", "uos"})
        self.assertTrue((ROOT / "kernel/arch/gflux/Kconfig").is_file())
        for version in ("6.6", "7.2"):
            arch = ROOT / "kernel" / ("linux-" + version) / "arch/gflux"
            self.assertTrue(arch.is_symlink())
            self.assertEqual(arch.resolve(), (ROOT / "kernel/arch/gflux").resolve())
            self.assertTrue((ROOT / "kernel/arch/gflux/versions" / version / "Makefile").is_file())
        self.assertFalse((ROOT / "kernel/linux-6.6/arch/flux").exists())
        self.assertFalse((ROOT / "flux/host/uos").exists())
        self.assertFalse((ROOT / "flux/legacy").exists())
        for component in ("gr0/linux/host", "flux/init"):
            self.assertFalse(list((ROOT / component).rglob("*.c")), component)
        self.assertTrue((ROOT / "flux/init/src/main.rs").is_file())
        self.assertFalse((ROOT / "include/flux/host/uos.h").exists())


if __name__ == "__main__":
    unittest.main()
