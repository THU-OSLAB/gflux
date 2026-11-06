#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Reject floating-point instructions in the RV64 Flux kernel's C objects.

LP64D remains the external ABI. Fixed FP registers prevent implicit compiler
allocation, while this check also catches explicit FP expressions/inline asm.
Assembly owns the full-context and native-callback floating-point boundaries.
Only the Python standard library is required by the kernel build.
"""

import argparse
from pathlib import Path
import re
import struct


def audit(path):
    data = path.read_bytes()
    if data[:6] != b"\x7fELF\x02\x01":
        raise ValueError(f"{path}: expected an ELF64 little-endian C object")
    if struct.unpack_from("<H", data, 18)[0] != 243:
        return None  # Native build tools are outside the RV64 kernel ABI.
    shoff = struct.unpack_from("<Q", data, 40)[0]
    stride, count, strings = struct.unpack_from("<HHH", data, 58)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * stride)
                for i in range(count)]
    names = sections[strings]
    names = data[names[4]:names[4] + names[5]]
    instructions = 0
    violations = []
    for section in sections:
        if not section[2] & 4 or section[1] == 8:  # SHF_EXECINSTR, SHT_NOBITS
            continue
        name = names[section[0]:].split(b"\0", 1)[0].decode()
        code = data[section[4]:section[4] + section[5]]
        pc = 0
        while pc < len(code):
            if pc + 2 > len(code):
                raise ValueError(f"{path}:{name}+{pc:#x}: partial instruction")
            half = int.from_bytes(code[pc:pc + 2], "little")
            size = 4 if half & 3 == 3 else 2
            if size == 4 and (half & 0x1f == 0x1f or pc + 4 > len(code)):
                raise ValueError(f"{path}:{name}+{pc:#x}: unsupported instruction length")
            insn = int.from_bytes(code[pc:pc + size], "little")
            if size == 2:
                fp = half & 3 in (0, 2) and half >> 13 in (1, 5)  # C.FLD/FSD
            else:
                fp = insn & 0x7f in (0x07, 0x27, 0x43, 0x47, 0x4b, 0x4f, 0x53, 0x57)
                fp |= insn & 0x7f == 0x73 and bool(insn >> 12 & 7) and insn >> 20 in (1, 2, 3)
            if fp:
                violations.append(f"{path}:{name}+{pc:#x}: FP instruction {insn:#x}")
            instructions += 1
            pc += size
    return instructions, violations


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    args = parser.parse_args()
    objects = instructions = 0
    violations = []
    for command in sorted(args.build.rglob(".*.o.cmd")):
        if not re.search(r"^source_.*\s*:=\s*.*\.c\s*$", command.read_text(), re.M):
            continue
        obj = command.with_name(command.name[1:-4])
        if not obj.exists():
            continue
        result = audit(obj)
        if result is None:
            continue
        objects += 1
        instructions += result[0]
        violations.extend(result[1])
    if not objects:
        raise SystemExit("integer ABI audit found no RV64 kernel C objects")
    if violations:
        raise SystemExit("integer ABI audit failed:\n" + "\n".join(violations[:40]))
    print(f"  INTABI  {objects} RV64 C objects, {instructions} instructions, no FP")


if __name__ == "__main__":
    main()
