//! Classic BPF program built from ordered OCI device rules.
use gflux_abi::launch::DeviceRule;

#[repr(C)]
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

/// The host accumulates permissions in input order. R2–R5 retain device type,
/// requested permissions, major and minor from bpf_cgroup_dev_ctx.
pub(super) fn compile(rules: &[DeviceRule]) -> Vec<Insn> {
    let i = Insn::new;
    let mut code = vec![
        i(LOAD_WORD, 2, 1, 0, 0),
        i(MOV_REG, 3, 2, 0, 0),
        i(AND_IMM, 2, 0, 0, 0xffff),
        i(RSHIFT_IMM, 3, 0, 0, 16),
        i(LOAD_WORD, 4, 1, 4, 0),
        i(LOAD_WORD, 5, 1, 8, 0),
        i(MOV_IMM, 0, 0, 0, 7),
    ];
    for rule in rules {
        let begin = code.len();
        for (reg, value) in [
            (2, (rule.kind != 0).then_some(rule.kind)),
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
