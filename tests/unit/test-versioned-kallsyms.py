#!/usr/bin/env python3
"""Round-trip the maintained 7.2 generator and runtime decoder across both VMAs."""
import argparse
import importlib.util
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("entry_fixture", ROOT / "tests/unit/test-versioned-entry.py")
FIXTURE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(FIXTURE)
BASE = 0x700004000000


def symbol_map(extra=()):
    symbols = [
        (0, "V", "test_cpu_zero"),
        (0x100, "V", "test_cpu_data"),
        (BASE, "T", "_text"),
        (BASE, "T", "_stext"),
        (BASE + 0x100, "T", "test_function"),
        (BASE + 0x1000, "T", "_etext"),
        (BASE + 0x2000, "D", "test_image_data"),
        (BASE + 0x3000, "T", "_sinittext"),
        (BASE + 0x4000, "T", "_einittext"),
        (BASE + 0x5000, "D", "_end"),
        *extra,
    ]
    return "".join(f"{address:016x} {kind} {name}\n" for address, kind, name in sorted(symbols))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="cc")
    args = parser.parse_args()
    source = FIXTURE.effective_header("scripts/kallsyms.c")
    runtime = FIXTURE.effective_header("kernel/kallsyms.c")
    decoder = FIXTURE.function(runtime, "unsigned long kallsyms_sym_address(")
    with tempfile.TemporaryDirectory(prefix="gflux-versioned-kallsyms-") as temporary:
        directory = Path(temporary)
        (directory / "generator.c").write_text(source)
        tool = directory / "kallsyms"
        subprocess.run([args.cc, "-O2", "-I" + str(ROOT / "kernel/linux-7.2/scripts/include"),
                        str(directory / "generator.c"), "-o", str(tool)], check=True)
        mapping = directory / "symbols"
        mapping.write_text(symbol_map())
        flags = [str(tool), "--all-symbols", "--pc-relative", "--absolute-percpu"]
        output = subprocess.run([*flags, str(mapping)], capture_output=True, text=True, check=True).stdout
        entries = re.findall(r"^\s*\.long\s+(-?\d+)\s*/\* ([A-Za-z])([^*]+) \*/", output, re.MULTILINE)
        expected = {name: address for address, _, name in [
            (0, "V", "test_cpu_zero"), (0x100, "V", "test_cpu_data"),
            (BASE + 0x100, "T", "test_function"), (BASE + 0x2000, "D", "test_image_data")
        ]}
        assert expected.keys() <= {name for _, _, name in entries}
        code = "#include <assert.h>\n#include <stdint.h>\n#define CONFIG_GFLUX_GUEST 1\n"
        code += "typedef uint32_t u32;\n"
        code += f"static const unsigned long kallsyms_relative_base = {BASE:#x}UL;\n"
        code += "static const int kallsyms_offsets[] = {" + ",".join(value for value, _, _ in entries) + "};\n"
        code += decoder + "\nint main(void) {\n"
        for index, (_, _, name) in enumerate(entries):
            if name in expected:
                code += f"assert(kallsyms_sym_address({index}) == {expected[name]:#x}UL);\n"
        code += "return 0;\n}\n"
        (directory / "decoder.c").write_text(code)
        subprocess.run([args.cc, "-O2", "-Wall", "-Wextra", "-Werror",
                        str(directory / "decoder.c"), "-o", str(directory / "decoder")], check=True)
        subprocess.run([str(directory / "decoder")], check=True)
        for address in (0x100000000, BASE + 0x80000000):
            mapping.write_text(symbol_map([(address, "D", "test_out_of_range")]))
            rejected = subprocess.run([*flags, str(mapping)], capture_output=True, text=True)
            assert rejected.returncode != 0 and "out of range" in rejected.stderr
    print("7.2 kallsyms: low per-CPU/high image addresses round-trip; overflow is rejected")


if __name__ == "__main__":
    main()
