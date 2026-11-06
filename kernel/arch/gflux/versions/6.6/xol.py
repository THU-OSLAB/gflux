# SPDX-License-Identifier: GPL-2.0
"""Select the 6.6 instruction algorithms before native exception entry."""


def instruction_core(source, path):
    return source[:source.index("/*\n * arch_uprobe_pre_xol - prepare to execute out of line.")]
