#!/usr/bin/env python3
"""Extract the trusted AE math function for the native layout-only diagnostic.

Run on the build host. This does not relink or modify the source ELF. Its
disassembly must be audited for position independence before executing it.
"""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("elf", type=Path)
parser.add_argument("output", type=Path)
args = parser.parse_args()
data = args.elf.read_bytes()
assert data[:6] == b"\x7fELF\x02\x01", "ELF64 little endian required"
header = struct.unpack_from("<16sHHIQQQIHHHHHH", data)
sections = [struct.unpack_from("<IIQQQQIIQQ", data, header[6] + i * header[11])
            for i in range(header[12])]
found = []
for section in sections:
    if section[1] != 2:  # SHT_SYMTAB, including the static function name.
        continue
    strings = sections[section[6]]
    names = data[strings[4]:strings[4] + strings[5]]
    for offset in range(section[4], section[4] + section[5], section[9]):
        name, info, _, index, address, size = struct.unpack_from("<IBBHQQ", data, offset)
        if names[name:names.find(b"\0", name)] != b"do_some_math":
            continue
        assert info & 15 == 2 and 0 < index < len(sections)
        target = sections[index]
        begin = target[4] + address - target[3]
        assert size > 0 and target[4] <= begin < begin + size <= target[4] + target[5]
        found.append(data[begin:begin + size])
assert len(found) == 1
assembly = subprocess.check_output(
    ["objdump", "-d", "--disassemble=do_some_math", str(args.elf)], text=True)
assert "%rip" not in assembly and "\tcall" not in assembly, "nonlocal reference requires audit"
args.output.write_bytes(found[0])
print(f"{args.elf}: bytes={len(found[0])} sha256={hashlib.sha256(found[0]).hexdigest()}")
print(assembly)
