# SPDX-License-Identifier: GPL-2.0
"""Select 7.2 instruction algorithms, excluding native probe installation."""


def instruction_core(source, path):
    prefix = source[:source.index("#ifdef CONFIG_X86_64\n\nstruct uretprobe_syscall_args")]
    rip = source[source.index("static void riprel_analyze("):
                 source.index("static int tramp_mremap(")]
    tail = source[source.index("struct uprobe_xol_ops {"):
                  source.index("/*\n * arch_uprobe_pre_xol - prepare to execute out of line.")]
    optimization = "\tif (can_optimize(&insn, addr))\n\t\tset_bit(ARCH_UPROBE_FLAG_CAN_OPTIMIZE, &auprobe->flags);\n"
    assert tail.count(optimization) == 1
    tail = tail.replace(optimization, "")
    # NOP recognition moved to insn-eval.c; retain the selected upstream algorithm.
    evaluator = (path.parents[1] / "lib/insn-eval.c").read_text()
    start = evaluator.index("bool insn_is_nop(")
    end = evaluator.index("\n}\n", start) + 3
    nop = evaluator[start:end].replace("bool insn_is_nop(", "static bool gflux_xol_is_nop(")
    tail = tail.replace("insn_is_nop(", "gflux_xol_is_nop(")
    return prefix + rip + nop + tail
