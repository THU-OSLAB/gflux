#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Reuse the in-tree Linux 6.6 uprobes instruction algorithms for gFlux.

The native x86 exception/debug-register entry is replaced by the gFlux adapter.
Reuse upstream relocation/step fixups with the explicit gFlux instruction
admission and opcode-map adjustments below.
"""
import pathlib
import importlib.util
import os
import sys

source = pathlib.Path(sys.argv[1]).read_text()
adapter = pathlib.Path(__file__).resolve().parents[1] / "versions" / os.environ.get("KERNEL_VERSION", "6.6") / "xol.py"
spec = importlib.util.spec_from_file_location("gflux_xol_api", adapter)
api = importlib.util.module_from_spec(spec)
spec.loader.exec_module(api)
body = ''.join(line for line in api.instruction_core(source, pathlib.Path(sys.argv[1])).splitlines(True)
               if not line.startswith('#include '))
assert body.count('current->utask') == 3
body = body.replace('struct uprobe_task', 'struct gflux_xol_state')
body = body.replace('current->utask', 'current->thread.xol')
body = body.replace('int arch_uprobe_analyze_insn(',
                    'static int gflux_xol_analyze_insn(')
# Keep the upstream prefix policy except checked NOTRACK near CALL/JMP,
# compiler NOP padding and legal locked memory RMW operations. Never strip
# prefixes from the executed bytes.
prefix_check = '\t\tattr = inat_get_opcode_attribute(p);\n'
assert body.count(prefix_check) == 1
body = body.replace(prefix_check,
                    '\t\tif ((p == 0x3e && gflux_xol_notrack(insn)) ||\n'
                    '\t\t    (p == 0x2e && gflux_xol_prefixed_nop(insn)) ||\n'
                    '\t\t    (p == 0xf0 && gflux_xol_locked_rmw(insn)))\n'
                    '\t\t\tcontinue;\n' + prefix_check)
# insn_decode already validates the VEX/EVEX opcode map via INAT. Do not
# reinterpret that map's single opcode byte as a legacy I/O, push, branch,
# or exception-masking opcode. Retain prefix checks and RIP relocation.
mask_check = '\t/* We should not singlestep on the exception masking instructions */\n'
assert body.count(mask_check) == 1
body = body.replace(mask_check, '\tif (gflux_insn_is_vector(insn))\n\t\treturn 0;\n\n' + mask_check)
branch_check = '\tret = branch_setup_xol_ops(auprobe, &insn);\n'
assert body.count(branch_check) == 1
body = body.replace(branch_check,
                    '\tif (gflux_insn_is_vector(&insn)) {\n'
                    '\t\triprel_analyze(auprobe, &insn);\n'
                    '\t\tauprobe->defparam.ilen = insn.length;\n'
                    '\t\tauprobe->defparam.fixups |= UPROBE_FIX_IP;\n'
                    '\t\tauprobe->ops = &default_xol_ops;\n'
                    '\t\treturn 0;\n\t}\n\n' + branch_check)
# Linux 6.6's generic opcode table omits group 0f ae. Keep its instruction
# masking/prefix checks, then admit only the arch's checked FP memory forms.
opcode_check = '\tif (test_bit(OPCODE1(insn), (unsigned long *)good_insns))\n'
assert body.count(opcode_check) == 1
body = body.replace(opcode_check,
                    '\tif (gflux_xol_fp_memory(insn))\n\t\treturn 0;\n\n' + opcode_check)
# gFlux names its register storage u64, whereas native x86 uses unsigned long.
# Keep typed register pointers consistent without changing field offsets.
assert body.count('static inline unsigned long *\nscratch_reg') == 1
assert body.count('unsigned long *sr = scratch_reg') == 2
body = body.replace('static inline unsigned long *\nscratch_reg',
                    'static inline u64 *\nscratch_reg')
body = body.replace('unsigned long *sr = scratch_reg', 'u64 *sr = scratch_reg')
body = body.replace('unsigned long *src_ptr = (void *)regs',
                    'u64 *src_ptr = (void *)regs')
pathlib.Path(sys.argv[2]).write_text(body)
