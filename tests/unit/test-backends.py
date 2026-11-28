#!/usr/bin/env python3
"""Check backend selection and both real Linux profiles without building."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("patches", ROOT / "scripts/linux-patches.py")
PATCHES = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PATCHES)


def environment():
    # Recursive make flags and the caller's profile must not select our cases.
    return {key: value for key, value in os.environ.items()
            if not key.startswith(("FLUX_", "CONFIG_FLUX_", "CONFIG_GFLUX_", "GFLUX_"))
            and key not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "BUILD_DIR", "OUTPUT",
                            "UPF_MM", "UPF_TLB", "MPK", "CROSS_COMPILE")}


def committed_linux_file(name):
    for prefix in ("linux", "gflux-r3"):
        result = subprocess.run(["git", "show", f"HEAD:{prefix}/{name}"],
                                cwd=ROOT, capture_output=True)
        if result.returncode == 0:
            return result.stdout
    raise AssertionError(f"Missing Linux import baseline: {name}")


class Selection(unittest.TestCase):
    def make(self, *args):
        return subprocess.run(["make", "--no-print-directory", "-s", "backend-info", *args],
                              cwd=ROOT, env=environment(), capture_output=True, text=True)

    def test_supported_matrix(self):
        cases = (("x86", "monitor", None), ("x86", "linux", "kmod"),
                 ("riscv", "linux", "kmod"), ("riscv", "linux", "umm"))
        for arch, backend, mm in cases:
            with self.subTest(arch=arch, backend=backend, mm=mm):
                args = [f"GFLUX_ARCH={arch}", f"GFLUX_BACKEND={backend}"]
                if mm:
                    args.append(f"GFLUX_MM={mm}")
                result = self.make(*args)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("Linux port: gflux\n", result.stdout)
                self.assertIn(f"GFLUX_BACKEND={backend}\n", result.stdout)
                self.assertIn(f"UPF_MM={int(mm == 'umm')}\n", result.stdout)
                if mm:
                    self.assertIn(f"build/6.6/{arch}-{mm}\n", result.stdout)

    def test_defaults_and_legacy_riscv_selection(self):
        self.assertIn("GFLUX_BACKEND=monitor", self.make().stdout)
        self.assertIn("GFLUX_BACKEND=linux", self.make("FLUX_ARCH=riscv").stdout)
        self.assertIn("GFLUX_MM=umm", self.make("FLUX_ARCH=riscv", "UPF_MM=1").stdout)

    def test_gflux_names_select_the_same_architecture(self):
        for arch, backend in (("x86", "guest"), ("x86", "kmod"),
                              ("riscv", "kmod"), ("riscv", "umm")):
            with self.subTest(arch=arch, backend=backend):
                result = self.make(f"GFLUX_ARCH={arch}", f"GFLUX_BACKEND={backend}")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f"GFLUX_ARCH={arch} GFLUX_BACKEND={'monitor' if backend == 'guest' else 'linux'}", result.stdout)
                self.assertIn("Linux port: gflux\n", result.stdout)

    def test_one_architecture_tree(self):
        architecture = ROOT / "kernel/arch/gflux"
        self.assertFalse((ROOT / "kernel/linux-6.6/arch/flux").exists())
        self.assertFalse((architecture / "isa").exists())
        for isa in ("x86", "riscv"):
            self.assertTrue((architecture / "arch" / isa / "Kconfig").is_file())
        self.assertTrue((ROOT / "flux/arch/x86/rewrite.rs").is_file())
        self.assertTrue((ROOT / "flux/Cargo.toml").is_file())

    def test_reject_inconsistent_profiles(self):
        cases = (("FLUX_ARCH=riscv", "FLUX_BACKEND=guest"),
                 ("FLUX_ARCH=x86", "FLUX_BACKEND=umm"),
                 ("FLUX_BACKEND=kmod", "UPF_MM=1"),
                 ("FLUX_ARCH=riscv", "FLUX_BACKEND=umm", "MPK=0"),
                 ("FLUX_ARCH=riscv", "FLUX_BACKEND=umm", "MPK=false"),
                 ("FLUX_BACKEND=guest", "UPF_MM=1"),
                 ("FLUX_BACKEND=guest", "UPF_MM=yes"),
                 ("FLUX_BACKEND=kmod", "UPF_TLB=uipi"),
                 ("GFLUX_ARCH=x86", "FLUX_ARCH=riscv"),
                 ("GFLUX_BACKEND=guest", "FLUX_BACKEND=kmod"),
                 ("FLUX_ARCH=x86 riscv",), ("FLUX_BACKEND=kmod guest",),
                 ("FLUX_BACKEND=invalid",))
        for args in cases:
            with self.subTest(args=args):
                result = self.make(*args)
                self.assertNotEqual(result.returncode, 0, result.stdout)


class Profiles(unittest.TestCase):
    def test_existing_host_configuration_is_migrated_without_losing_options(self):
        with tempfile.TemporaryDirectory(prefix="gflux-config-") as temporary:
            build = Path(temporary)
            config = build / "kernel/.config"
            config.parent.mkdir()
            config.write_text("CONFIG_FLUX=y\nCONFIG_FLUX_LINUX66_COMPAT=y\n"
                              "# CONFIG_FLUX_UPF_MM is not set\nCONFIG_NR_CPUS=4\n")
            config.chmod(0o640)
            command = [sys.executable, str(ROOT / "scripts/native-build.py"),
                       "--build-dir", str(build), "--", sys.executable, "-c", "pass"]
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(config.read_text(),
                             "CONFIG_GFLUX_HOST=y\nCONFIG_GFLUX_NATIVE_FULL=y\n"
                             "# CONFIG_GFLUX_UPF_MM is not set\nCONFIG_NR_CPUS=4\n"
                             "\nCONFIG_GFLUX=y\n")
            self.assertEqual(config.stat().st_mode & 0o777, 0o640)
            before = config.stat().st_mtime_ns
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(config.stat().st_mtime_ns, before)

    def test_profiles_restore_on_failure_and_share_lock(self):
        directories = [ROOT / "kernel/patches/6.6/monitor", ROOT / "kernel/patches/6.6/linux"]
        series = [PATCHES.Series(directory) for directory in directories]
        paths = set().union(*(item.paths for item in series))
        with tempfile.TemporaryDirectory(prefix="gflux-profiles-") as temporary:
            source = Path(temporary)
            # Read committed bases so this also works inside an active build.
            for name in paths:
                file = source / name
                file.parent.mkdir(parents=True, exist_ok=True)
                data = committed_linux_file(name)
                file.write_bytes(data)
            before = {name: (source / name).read_bytes() for name in paths}
            for index, item in enumerate(series):
                with self.subTest(profile=directories[index].name):
                    state, applied = item.state(item.snapshot(source))
                    self.assertEqual(state, "base")
                    for name, value in applied.items():
                        if Path(name).name.startswith("Kconfig"):
                            self.assertNotRegex(
                                value[0].decode(),
                                r"(?m)^\s*(?:config|menuconfig|default|def_bool|select|imply|depends on|range)"
                                r"\s+[^\n]*\bFLUX(?:_[A-Z0-9_]+)?\b",
                                f"Legacy architecture selector in {name}")
                    command = [sys.executable, str(ROOT / "scripts/linux-patches.py"),
                               "--source", str(source), "--patch-dir", str(directories[index]),
                               "--cwd", str(source), "run", "--"]
                    other = [sys.executable, str(ROOT / "scripts/linux-patches.py"),
                             "--source", str(source), "--patch-dir", str(directories[1 - index]),
                             "--expect", "base", "check"]
                    probe = ("import subprocess,sys; "
                             "r=subprocess.run(sys.argv[1:],capture_output=True,text=True); "
                             "assert r.returncode != 0 and 'owns this source' in r.stderr; "
                             "sys.exit(17)")
                    result = subprocess.run([*command, sys.executable, "-c", probe, *other],
                                            env=environment(), capture_output=True, text=True)
                    self.assertEqual(result.returncode, 17, result.stderr)
                    self.assertEqual({name: (source / name).read_bytes() for name in paths}, before)


if __name__ == "__main__":
    unittest.main()
