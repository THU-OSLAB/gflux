//! Install the OCI device access policy on a private guest cgroup v2 ancestor.
use crate::sys;
use gflux_abi::launch::DeviceRule;
use std::fs::{self, File};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

const ROOT: &str = "/gflux-cgroup";
const POLICY: &str = "/gflux-cgroup/policy";
const WORKLOAD: &str = "/gflux-cgroup/policy/workload";

/// Holds the policy cgroup open across the child's cgroup namespace transition.
pub struct DeviceGroup(File);

impl DeviceGroup {
    pub fn join() -> io::Result<Self> {
        sys::mkdir(ROOT, 0o700)?;
        sys::mount(
            Some(c"none"),
            c"/gflux-cgroup",
            Some(c"cgroup2"),
            libc::MS_NOSUID | libc::MS_NODEV | libc::MS_NOEXEC,
            None,
        )?;
        fs::create_dir(POLICY)?;
        fs::create_dir(WORKLOAD)?;
        let policy = File::open(POLICY)?;
        fs::write(format!("{WORKLOAD}/cgroup.procs"), b"0")?;
        Ok(Self(policy))
    }

    /// Attach before exec, after the trusted init has prepared the device nodes.
    pub fn enforce(&self, rules: &[DeviceRule]) -> io::Result<()> {
        let insns = compile(rules);
        let attr = Load {
            program_type: CGROUP_DEVICE_PROGRAM,
            count: insns.len() as u32,
            instructions: insns.as_ptr() as u64,
            license: c"GPL".as_ptr() as u64,
        };
        // SAFETY: attr is the aligned Linux bpf_attr load prefix. Both buffers
        // remain live for the synchronous verifier call.
        let fd: OwnedFd = sys::fd(
            unsafe { libc::syscall(libc::SYS_bpf, PROG_LOAD, &attr, size_of::<Load>()) as i32 },
            "load device policy",
        )?;
        let attach = Attach {
            target: self.0.as_raw_fd() as u32,
            program: fd.as_raw_fd() as u32,
            attach_type: CGROUP_DEVICE_ATTACH,
            flags: 0,
        };
        // SAFETY: the cgroup and program descriptors are owned across attachment.
        sys::check(
            unsafe { libc::syscall(libc::SYS_bpf, PROG_ATTACH, &attach, size_of::<Attach>()) },
            "attach device policy",
        )?;
        Ok(())
    }
}

const PROG_LOAD: u32 = 5;
const PROG_ATTACH: u32 = 8;
const CGROUP_DEVICE_PROGRAM: u32 = 15;
const CGROUP_DEVICE_ATTACH: u32 = 6;

#[repr(C)]
struct Load {
    program_type: u32,
    count: u32,
    instructions: u64,
    license: u64,
}
#[repr(C)]
struct Attach {
    target: u32,
    program: u32,
    attach_type: u32,
    flags: u32,
}

#[repr(C)]
struct Insn {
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
fn compile(rules: &[DeviceRule]) -> Vec<Insn> {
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
