//! OCI seccomp policy and its compilation into a bounded BPF program.
use super::libseccomp::{Comparison, Compiler};
use serde::Deserialize;
use std::ffi::CString;
use std::io;

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub(crate) struct Policy {
    default_action: String,
    default_errno_ret: Option<u16>,
    #[serde(default)]
    architectures: Vec<String>,
    #[serde(default)]
    syscalls: Vec<Rule>,
    #[serde(default)]
    flags: Vec<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Rule {
    names: Vec<String>,
    action: String,
    errno_ret: Option<u16>,
    #[serde(default)]
    args: Vec<Argument>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Argument {
    index: u32,
    value: u64,
    #[serde(default)]
    value_two: u64,
    op: String,
}

fn action(name: &str, data: Option<u16>) -> io::Result<u32> {
    match (name, data) {
        ("SCMP_ACT_ALLOW", None) => Ok(0x7fff0000),
        ("SCMP_ACT_KILL" | "SCMP_ACT_KILL_THREAD", None) => Ok(0),
        ("SCMP_ACT_KILL_PROCESS", None) => Ok(0x80000000),
        ("SCMP_ACT_LOG", None) => Ok(0x7ffc0000),
        ("SCMP_ACT_TRAP", None) => Ok(0x00030000),
        ("SCMP_ACT_ERRNO", n) => Ok(0x00050000 | u32::from(n.unwrap_or(libc::EPERM as u16))),
        ("SCMP_ACT_TRACE", n) => Ok(0x7ff00000 | u32::from(n.unwrap_or(libc::EPERM as u16))),
        _ => Err(io::Error::other(format!(
            "unsupported seccomp action or data for {name}"
        ))),
    }
}

impl Argument {
    fn comparison(&self) -> io::Result<Comparison> {
        if self.index >= 6 {
            return Err(io::Error::other("seccomp argument index exceeds five"));
        }
        let op = match self.op.as_str() {
            "SCMP_CMP_NE" => 1,
            "SCMP_CMP_LT" => 2,
            "SCMP_CMP_LE" => 3,
            "SCMP_CMP_EQ" => 4,
            "SCMP_CMP_GE" => 5,
            "SCMP_CMP_GT" => 6,
            "SCMP_CMP_MASKED_EQ" => 7,
            other => {
                return Err(io::Error::other(format!(
                    "unsupported seccomp comparison {other}"
                )));
            }
        };
        Ok(Comparison::new(self.index, op, self.value, self.value_two))
    }
}

impl Policy {
    pub(crate) fn compile(&self) -> io::Result<Vec<u64>> {
        if !self.flags.is_empty() {
            return Err(io::Error::other("unsupported seccomp filter flags"));
        }
        let default = action(&self.default_action, self.default_errno_ret)?;
        let compiler = Compiler::load()?;
        let filter = compiler.compile_filter(default)?;
        for arch in &self.architectures {
            let token = match arch.as_str() {
                "SCMP_ARCH_NATIVE" | "SCMP_ARCH_X86_64" => continue,
                "SCMP_ARCH_X86" => 0x40000003,
                "SCMP_ARCH_X32" => 0x4000003e,
                _ => {
                    return Err(io::Error::other(format!(
                        "unsupported seccomp architecture {arch}"
                    )));
                }
            };
            filter.add_arch(token)?;
        }
        for rule in &self.syscalls {
            let verdict = action(&rule.action, rule.errno_ret)?;
            if rule.names.is_empty() || rule.args.len() > 6 {
                return Err(io::Error::other("invalid seccomp rule"));
            }
            let comparisons = rule
                .args
                .iter()
                .map(Argument::comparison)
                .collect::<io::Result<Vec<_>>>()?;
            for name in &rule.names {
                let name = CString::new(name.as_str())?;
                // Like runc, a name this libseccomp does not know falls back to
                // the default action.
                let number = filter.resolve(&name);
                if number == -1 {
                    eprintln!("gflux-manager: seccomp: libseccomp does not know {name:?}");
                } else {
                    filter.add_rule(verdict, number, &comparisons)?;
                }
            }
        }
        filter.export()
    }
}
