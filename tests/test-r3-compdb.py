#!/usr/bin/env python3
"""Metadata-only tests for remote-to-local compilation command translation."""
import importlib.util
from pathlib import Path
import unittest

SPEC = importlib.util.spec_from_file_location(
    "compdb", Path(__file__).resolve().parents[1] / "scripts/sync-r3-compdb.py")
COMPDB = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(COMPDB)


class Translation(unittest.TestCase):
    def test_source_build_and_quoted_definitions(self):
        records = [{
            "directory": "/remote/repo/build/on",
            "file": "/remote/repo/gflux-r3/arch/gflux/kernel/irq.c",
            "command": 'gcc -I/remote/repo/gflux-r3/include -I./include '
                       '-include /remote/repo/build/on/include/generated/autoconf.h '
                       """-DKBUILD_MODNAME='"irq"' -c """
                       '/remote/repo/gflux-r3/arch/gflux/kernel/irq.c',
        }]
        entry = COMPDB.convert(records, "/remote/repo", "/remote/repo/build/on",
                               "/local/repo", "/local/repo/build/index")[0]
        self.assertEqual(entry["directory"], "/local/repo/build/index")
        self.assertEqual(entry["file"], "/local/repo/gflux-r3/arch/gflux/kernel/irq.c")
        self.assertIn("-I/local/repo/gflux-r3/include", entry["arguments"])
        self.assertIn("-I./include", entry["arguments"])
        self.assertIn("/local/repo/build/index/include/generated/autoconf.h",
                      entry["arguments"])
        self.assertIn('-DKBUILD_MODNAME="irq"', entry["arguments"])

    def test_generated_source_and_arguments_with_spaces(self):
        records = [{
            "directory": "/remote repo/build",
            "file": "/remote repo/build/arch/gflux/kernel/capflags.c",
            "arguments": ["gcc", "-I/remote repo/gflux-r3/include", "-c",
                          "/remote repo/build/arch/gflux/kernel/capflags.c"],
        }]
        entry = COMPDB.convert(records, "/remote repo", "/remote repo/build",
                               "/local repo", "/local repo/index")[0]
        self.assertEqual(entry["file"], "/local repo/index/arch/gflux/kernel/capflags.c")
        self.assertIn("-I/local repo/gflux-r3/include", entry["arguments"])


if __name__ == "__main__":
    unittest.main()
