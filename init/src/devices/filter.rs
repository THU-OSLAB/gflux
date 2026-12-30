//! eBPF (`BPF_PROG_TYPE_CGROUP_DEVICE`) program built from ordered OCI device rules.
use gflux_abi::launch::{DEVICE_ACCESS_MASK, DEVICE_ALL, DeviceRule};

/// Single 64-bit Linux eBPF instruction (`struct bpf_insn`).
#[repr(C)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(super) struct Insn {
    code: u8,
    registers: u8,
    offset: i16,
    immediate: i32,
}

impl Insn {
    fn new(code: u8, dst: u8, src: u8, offset: i16, imm: u32) -> Self {
        Self {
            code,
            registers: (src << 4) | dst,
            offset,
            immediate: imm as i32,
        }
    }
}

const LOAD_WORD: u8 = 0x61;
const MOV_IMM: u8 = 0xb4;
const MOV_REG: u8 = 0xbc;
const AND_IMM: u8 = 0x54;
const AND_REG: u8 = 0x5c;
const OR_IMM: u8 = 0x44;
const RSHIFT_IMM: u8 = 0x74;
const JNE_IMM: u8 = 0x56;
const JEQ_REG: u8 = 0x1e;
const EXIT: u8 = 0x95;

/// Compile ordered OCI device rules into an eBPF `BPF_PROG_TYPE_CGROUP_DEVICE`
/// program executed by the guest kernel.
///
/// R0 accumulates allowed access bits (`DEVICE_ACCESS_MASK` initially) in rule
/// order. R2–R5 hold device type, requested access mask, major, and minor
/// loaded from `struct bpf_cgroup_dev_ctx`.
pub(super) fn compile(rules: &[DeviceRule]) -> Vec<Insn> {
    let i = Insn::new;
    let mut code = vec![
        i(LOAD_WORD, 2, 1, 0, 0),
        i(MOV_REG, 3, 2, 0, 0),
        i(AND_IMM, 2, 0, 0, 0xffff),
        i(RSHIFT_IMM, 3, 0, 0, 16),
        i(LOAD_WORD, 4, 1, 4, 0),
        i(LOAD_WORD, 5, 1, 8, 0),
        i(MOV_IMM, 0, 0, 0, DEVICE_ACCESS_MASK),
    ];
    for rule in rules {
        let begin = code.len();
        for (reg, value) in [
            (2, (rule.kind != DEVICE_ALL).then_some(rule.kind)),
            (4, rule.major),
            (5, rule.minor),
        ] {
            if let Some(value) = value {
                code.push(i(JNE_IMM, reg, 0, 0, value));
            }
        }
        let update = code.len();
        for (n, insn) in code[begin..update].iter_mut().enumerate() {
            insn.offset = (update - begin - n) as i16;
        }
        code.push(if rule.allow {
            i(OR_IMM, 0, 0, 0, rule.access)
        } else {
            i(AND_IMM, 0, 0, 0, !rule.access)
        });
    }
    code.extend([
        i(AND_REG, 0, 3, 0, 0),
        i(JEQ_REG, 0, 3, 2, 0),
        i(MOV_IMM, 0, 0, 0, 0),
        i(EXIT, 0, 0, 0, 0),
        i(MOV_IMM, 0, 0, 0, 1),
        i(EXIT, 0, 0, 0, 0),
    ]);
    code
}

#[cfg(test)]
mod tests {
    use super::*;
    use gflux_abi::launch::{DEVICE_BLOCK, DEVICE_CHAR, DEVICE_MKNOD, DEVICE_READ, DEVICE_WRITE};

    #[test]
    fn compiles_ordered_rules_with_exact_branch_offsets() {
        let rules = [
            DeviceRule {
                allow: false,
                kind: DEVICE_ALL,
                major: None,
                minor: None,
                access: DEVICE_MKNOD | DEVICE_READ | DEVICE_WRITE,
            },
            DeviceRule {
                allow: true,
                kind: DEVICE_CHAR,
                major: Some(1),
                minor: Some(3),
                access: DEVICE_READ | DEVICE_WRITE,
            },
            DeviceRule {
                allow: false,
                kind: DEVICE_BLOCK,
                major: Some(8),
                minor: None,
                access: DEVICE_WRITE,
            },
        ];
        let insns = compile(&rules);
        // 7 prologue + (0+1) + (3+1) + (2+1) + 6 epilogue = 21 instructions.
        assert_eq!(insns.len(), 21);
        assert_eq!(insns[6].immediate, DEVICE_ACCESS_MASK as i32);
        // Second rule: 3 guards jumping over the OR update instruction.
        assert_eq!(insns[8].offset, 3);
        assert_eq!(insns[9].offset, 2);
        assert_eq!(insns[10].offset, 1);
        assert_eq!(insns[11].code, OR_IMM);
        // Third rule: 2 guards jumping over the AND update instruction.
        assert_eq!(insns[12].offset, 2);
        assert_eq!(insns[13].offset, 1);
        assert_eq!(insns[14].code, AND_IMM);
    }
}
