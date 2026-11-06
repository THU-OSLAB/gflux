#!/usr/bin/env python3
"""Transactions are tested only in disposable source trees, never linux."""
import difflib
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parent.parent.parent
TOOL = ROOT / "scripts/linux-patches.py"
BASE = "one\ntwo\nthree\ntail one\ntail two\n"
MIDDLE = "one\nTWO\nthree\ntail one\ntail two\n"
APPLIED = "one\nTWO\nTHREE\ntail one\ntail two\n"


class PatchTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="gflux-patch-test.")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.source, self.patches = self.root / "source", self.root / "patches"
        self.source.mkdir()
        self.patches.mkdir()
        self.file = self.source / "file.c"
        self.file.write_text(BASE)
        self.file.chmod(0o640)
        # Deliberately not filename order; the second patch requires the first.
        self.patch("z-first.patch", BASE, MIDDLE)
        self.patch("a-second.patch", MIDDLE, APPLIED)
        (self.patches / "series").write_text("z-first.patch\na-second.patch\n")

    def patch(self, name, old, new):
        lines = difflib.unified_diff(old.splitlines(True), new.splitlines(True),
                                     fromfile="a/file.c", tofile="b/file.c", n=1)
        (self.patches / name).write_text("diff --git a/file.c b/file.c\n" + "".join(lines))

    def command(self, mode, *command, options=()):
        return [sys.executable, str(TOOL), "--source", str(self.source),
                "--patch-dir", str(self.patches), "--cwd", str(self.source),
                *options, mode, *( ["--", *command] if command else [])]

    def call(self, mode, *command, options=(), expected=0):
        result = subprocess.run(self.command(mode, *command, options=options),
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        return result

    def test_state_order_and_idempotence(self):
        self.call("check", options=("--expect", "base"))
        self.call("check", expected=1)
        self.call("apply")
        self.assertEqual(self.file.read_text(), APPLIED)
        inode = self.file.stat().st_ino
        self.call("apply")
        self.assertEqual(self.file.stat().st_ino, inode)
        manifest = json.loads(self.call("manifest").stdout)
        self.assertEqual([p["name"] for p in manifest["patches"]], ["z-first.patch", "a-second.patch"])
        self.assertEqual(manifest["files"]["file.c"]["mode"], 0o640)
        self.call("reverse")
        self.call("reverse")
        self.assertEqual(self.file.read_text(), BASE)

    def test_make_jobserver_survives_transaction(self):
        reader, writer = os.pipe()
        self.addCleanup(os.close, reader)
        self.addCleanup(os.close, writer)
        env = dict(os.environ, MAKEFLAGS=f" -j --jobserver-auth={reader},{writer}")
        probe = ("import os,sys; r,w=map(int,sys.argv[1:]); "
                 "os.write(w,b'x'); assert os.read(r,1)==b'x'")
        result = subprocess.run(self.command("run", sys.executable, "-c", probe,
                                              str(reader), str(writer)),
                                env=env, pass_fds=(reader, writer),
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.file.read_text(), BASE)

    def test_failure_restores_base_and_preserves_unrelated_files(self):
        note = self.source / "user-note"
        note.write_text("keep me\n")
        self.call("run", sys.executable, "-c",
                  "from pathlib import Path; import sys; "
                  f"assert Path('file.c').read_text() == {APPLIED!r}; sys.exit(17)",
                  expected=17)
        self.assertEqual(self.file.read_text(), BASE)
        self.assertEqual(self.file.stat().st_mode & 0o777, 0o640)
        self.assertEqual(note.read_text(), "keep me\n")

    def test_plain_unified_diff_roundtrip(self):
        for name in ("z-first.patch", "a-second.patch"):
            patch = self.patches / name
            patch.write_text("Subject: ordinary unified diff\n\n" + patch.read_text().split("\n", 1)[1])
        self.call("apply")
        self.assertEqual(self.file.read_text(), APPLIED)
        self.call("reverse")
        self.assertEqual(self.file.read_text(), BASE)

    def test_pinned_restoration_checks_virtual_base_without_reversing_source(self):
        pin = self.root / 'restored.sha256'
        pin.write_text(hashlib.sha256(BASE.encode()).hexdigest() + '  file.c\n')
        check = [sys.executable, str(ROOT / 'scripts/check-linux-restorations.py'),
                 '--source', str(self.source), '--patch-dir', str(self.patches),
                 '--hashes', str(pin)]
        for applied in (False, True):
            if applied:
                self.call('apply')
            before = self.file.read_bytes()
            result = subprocess.run(check, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(self.file.read_bytes(), before)
        self.file.write_text(APPLIED + 'unrelated drift\n')
        before = self.file.read_bytes()
        result = subprocess.run(check, capture_output=True, text=True, timeout=30)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.file.read_bytes(), before)

    def test_inconsistent_file_headers_are_rejected(self):
        patch = self.patches / "z-first.patch"
        original = patch.read_text()
        for replacement in ("+++ b/other.c", "+++ b/../outside", "+++ /dev/null"):
            with self.subTest(header=replacement):
                patch.write_text(original.replace("+++ b/file.c", replacement))
                self.call("apply", expected=1)
                self.assertEqual(self.file.read_text(), BASE)

    def test_already_applied_run_stays_applied(self):
        self.call("apply")
        self.call("run", sys.executable, "-c", "raise SystemExit(19)", expected=19)
        self.assertEqual(self.file.read_text(), APPLIED)

    def test_dirty_context_outside_hunks_is_preserved(self):
        self.file.write_text(BASE + "user addition\n")
        self.call("apply")
        self.call("reverse")
        self.assertEqual(self.file.read_text(), BASE + "user addition\n")

    def test_conflicting_or_mixed_series_never_changes_source(self):
        self.file.write_text(MIDDLE)
        self.call("apply", expected=1)
        self.assertEqual(self.file.read_text(), MIDDLE)
        self.file.write_text(BASE)
        self.patch("a-second.patch", MIDDLE.replace("three", "missing"), APPLIED)
        self.call("run", sys.executable, "-c", "raise SystemExit(0)", expected=1)
        self.assertEqual(self.file.read_text(), BASE)

    def test_command_edit_is_retained_and_recovery_is_available(self):
        result = self.call("run", sys.executable, "-c",
                           "from pathlib import Path; p=Path('file.c'); p.write_text(p.read_text()+'user edit\\n')",
                           expected=1)
        self.assertEqual(self.file.read_text(), APPLIED + "user edit\n")
        recovery = Path(re.search(r"recovery retained at (.+)", result.stderr)[1])
        self.assertEqual(recovery.parent, Path(tempfile.gettempdir()))
        self.assertTrue(recovery.name.startswith("gflux-linux-patches-recovery."))
        self.addCleanup(shutil.rmtree, recovery)
        self.assertEqual((recovery / "file.c").read_text(), BASE)

    def test_symlink_and_path_escape_are_rejected(self):
        outside = self.root / "outside"
        outside.write_text(BASE)
        self.file.unlink()
        self.file.symlink_to(outside)
        self.call("apply", expected=1)
        self.assertEqual(outside.read_text(), BASE)
        self.file.unlink()
        self.file.write_text(BASE)
        patch = self.patches / "z-first.patch"
        patch.write_text(patch.read_text().replace("file.c", "../outside"))
        self.call("apply", expected=1)
        self.assertEqual(outside.read_text(), BASE)

    def start_waiter(self):
        ready = self.root / "ready"
        ready.unlink(missing_ok=True)
        code = ("import os,time; from pathlib import Path; "
                f"ready=Path({str(ready)!r}); temporary=ready.with_suffix('.tmp'); "
                "temporary.write_text(str(os.getpid())); temporary.replace(ready); time.sleep(30)")
        process = subprocess.Popen(self.command("run", sys.executable, "-c", code),
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        def finish():
            if process.poll() is None:
                process.terminate()
            process.communicate(timeout=12)
        self.addCleanup(finish)
        deadline = time.monotonic() + 5
        while not ready.exists() and process.poll() is None and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertTrue(ready.exists())
        return process, int(ready.read_text())

    def test_catchable_signals_restore_source_and_stop_child(self):
        for sig in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM):
            with self.subTest(signal=sig):
                process, child = self.start_waiter()
                process.send_signal(sig)
                process.communicate(timeout=12)
                self.assertEqual(process.returncode, 128 + sig)
                self.assertEqual(self.file.read_text(), BASE)
                with self.assertRaises(ProcessLookupError):
                    os.kill(child, 0)

    def test_source_lock_excludes_other_transaction(self):
        process, _child = self.start_waiter()
        result = self.call("check", expected=1)
        self.assertIn("owns this source", result.stderr)
        process.terminate()
        process.communicate(timeout=12)
        self.assertEqual(self.file.read_text(), BASE)

    def test_build_stamp_forces_unknown_changed_or_tampered_artifacts(self):
        config, stamp, artifact = (self.root / name for name in ("config", "stamp.json", "artifact"))
        config.write_text("CONFIG_TEST=y\n")
        options = ("--config", str(config), "--stamp", str(stamp),
                   "--compiler", sys.executable, "--rebuild-arg=--force", "--artifact", str(artifact))
        command = [sys.executable, "-c", "from pathlib import Path; "
                   f"Path({str(artifact)!r}).write_bytes(Path('file.c').read_bytes())"]
        def build(forced):
            self.call("run", *command, options=options)
            value = json.loads(stamp.read_text())
            self.assertEqual(value["status"], "complete")
            self.assertEqual(value["executed_command"][-1] == "--force", forced)
            self.assertEqual(value["artifacts"][str(artifact)], hashlib.sha256(APPLIED.encode()).hexdigest())
            self.assertEqual(self.file.read_text(), BASE)
        build(True)
        build(False)
        artifact.write_text("tampered")
        build(True)
        config.write_text("CONFIG_TEST=n\n")
        build(True)
        patch = self.patches / "z-first.patch"
        patch.write_text("Subject: updated provenance\n\n" + patch.read_text())
        build(True)
        self.call("run", sys.executable, "-c", "raise SystemExit(23)", options=options, expected=23)
        self.assertEqual(json.loads(stamp.read_text())["status"], "failed")
        build(True)

    def test_real_series_roundtrip_in_disposable_tree(self):
        self.patches = ROOT / "kernel/patches/6.6/monitor"
        spec = importlib.util.spec_from_file_location("linux_patches", TOOL)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        names = module.Series(self.patches).paths
        original = {}
        for name in names:
            file = self.source / name
            file.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / "kernel/linux-6.6" / name, file)
            original[name] = file.read_bytes()
        state = subprocess.run(
            [sys.executable, str(TOOL), "--source", str(self.source),
             "--patch-dir", str(self.patches), "--expect", "any", "check"],
            check=True, capture_output=True, text=True,
        ).stdout
        if "Linux patches: base;" in state:
            self.call("apply")
            self.call("check")
            self.call("reverse")
        else:
            self.assertIn("Linux patches: applied;", state)
            self.call("reverse")
            self.call("check", options=("--expect", "base"))
            self.call("apply")
        self.assertEqual({name: (self.source / name).read_bytes() for name in names}, original)


if __name__ == "__main__":
    unittest.main()
