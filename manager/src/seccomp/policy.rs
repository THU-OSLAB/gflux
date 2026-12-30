//! OCI seccomp policy and its compilation into a bounded BPF program.
use super::libseccomp::{Comparison, Compiler};
use serde::Deserialize;
use std::ffi::CString;
use std::io;

/// OCI `linux.seccomp` policy compiled once into classic BPF instructions.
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
        ("SCMP_ACT_ALLOW", None) => Ok(0x7fff_0000),
        ("SCMP_ACT_KILL" | "SCMP_ACT_KILL_THREAD", None) => Ok(0),
        ("SCMP_ACT_KILL_PROCESS", None) => Ok(0x8000_0000),
        ("SCMP_ACT_LOG", None) => Ok(0x7ffc_0000),
        ("SCMP_ACT_TRAP", None) => Ok(0x0003_0000),
        ("SCMP_ACT_ERRNO", n) => Ok(0x0005_0000 | u32::from(n.unwrap_or(libc::EPERM as u16))),
        ("SCMP_ACT_TRACE", n) => Ok(0x7ff0_0000 | u32::from(n.unwrap_or(libc::EPERM as u16))),
        _ => Err(io::Error::other(format!(
            "unsupported seccomp action {name:?} with data {data:?}"
        ))),
    }
}

fn arch_token(arch: &str) -> io::Result<Option<u32>> {
    match arch {
        "SCMP_ARCH_NATIVE" | "SCMP_ARCH_X86_64" => Ok(None),
        "SCMP_ARCH_X86" => Ok(Some(0x4000_0003)),
        "SCMP_ARCH_X32" => Ok(Some(0x4000_003e)),
        _ => Err(io::Error::other(format!(
            "unsupported seccomp architecture {arch:?}"
        ))),
    }
}

impl Argument {
    fn comparison(&self) -> io::Result<Comparison> {
        if self.index >= 6 {
            return Err(io::Error::other(format!(
                "seccomp argument index {} exceeds maximum 5",
                self.index
            )));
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
                    "unsupported seccomp comparison {other:?}"
                )));
            }
        };
        Ok(Comparison::new(self.index, op, self.value, self.value_two))
    }
}

struct ValidatedPolicy {
    default: u32,
    extra_arches: Vec<u32>,
    rules: Vec<(u32, Vec<CString>, Vec<Comparison>)>,
}

impl Policy {
    fn validate(&self) -> io::Result<ValidatedPolicy> {
        if !self.flags.is_empty() {
            return Err(io::Error::other(format!(
                "unsupported seccomp filter flags {:?}",
                self.flags
            )));
        }
        let default = action(&self.default_action, self.default_errno_ret)?;
        let mut extra_arches = Vec::new();
        for arch in &self.architectures {
            if let Some(token) = arch_token(arch)? {
                extra_arches.push(token);
            }
        }
        let mut rules = Vec::with_capacity(self.syscalls.len());
        for rule in &self.syscalls {
            let verdict = action(&rule.action, rule.errno_ret)?;
            if rule.names.is_empty() {
                return Err(io::Error::other(
                    "seccomp rule must name at least one syscall",
                ));
            }
            if rule.args.len() > 6 {
                return Err(io::Error::other(format!(
                    "seccomp rule for {:?} has {} argument comparisons, maximum is 6",
                    rule.names,
                    rule.args.len()
                )));
            }
            let comparisons = rule
                .args
                .iter()
                .map(Argument::comparison)
                .collect::<io::Result<Vec<_>>>()?;
            let names = rule
                .names
                .iter()
                .map(|name| CString::new(name.as_str()).map_err(io::Error::other))
                .collect::<io::Result<Vec<_>>>()?;
            rules.push((verdict, names, comparisons));
        }
        Ok(ValidatedPolicy {
            default,
            extra_arches,
            rules,
        })
    }

    /// Validate and compile the OCI seccomp policy into classic BPF words.
    pub(crate) fn compile(&self) -> io::Result<Vec<u64>> {
        let validated = self.validate()?;
        let compiler = Compiler::load()?;
        let filter = compiler.compile_filter(validated.default)?;
        for token in validated.extra_arches {
            filter.add_arch(token)?;
        }
        for (verdict, names, comparisons) in validated.rules {
            for name in names {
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

#[cfg(test)]
mod tests {
    use super::*;
    use crate::seccomp::libseccomp::decode_bpf;
    use gflux_abi::launch::MAX_SECCOMP_INSNS;

    #[test]
    fn actions_default_errno_to_eperm_and_reject_invalid_data() {
        assert_eq!(action("SCMP_ACT_ALLOW", None).unwrap(), 0x7fff_0000);
        assert_eq!(action("SCMP_ACT_KILL", None).unwrap(), 0);
        assert_eq!(action("SCMP_ACT_KILL_THREAD", None).unwrap(), 0);
        assert_eq!(action("SCMP_ACT_KILL_PROCESS", None).unwrap(), 0x8000_0000);
        assert_eq!(action("SCMP_ACT_LOG", None).unwrap(), 0x7ffc_0000);
        assert_eq!(action("SCMP_ACT_TRAP", None).unwrap(), 0x0003_0000);
        assert_eq!(
            action("SCMP_ACT_ERRNO", None).unwrap(),
            0x0005_0000 | libc::EPERM as u32
        );
        assert_eq!(
            action("SCMP_ACT_ERRNO", Some(libc::EACCES as u16)).unwrap(),
            0x0005_0000 | libc::EACCES as u32
        );
        assert_eq!(
            action("SCMP_ACT_TRACE", None).unwrap(),
            0x7ff0_0000 | libc::EPERM as u32
        );
        assert!(action("SCMP_ACT_ALLOW", Some(1)).is_err());
        assert!(action("SCMP_ACT_UNKNOWN", None).is_err());
    }

    #[test]
    fn argument_comparisons_map_all_ops_and_enforce_register_bounds() {
        let ops = [
            ("SCMP_CMP_NE", 1),
            ("SCMP_CMP_LT", 2),
            ("SCMP_CMP_LE", 3),
            ("SCMP_CMP_EQ", 4),
            ("SCMP_CMP_GE", 5),
            ("SCMP_CMP_GT", 6),
            ("SCMP_CMP_MASKED_EQ", 7),
        ];
        for (idx, (op, expected)) in ops.into_iter().enumerate() {
            let arg = Argument {
                index: (idx % 6) as u32,
                value: 0x10,
                value_two: 0x20,
                op: op.into(),
            };
            assert_eq!(
                arg.comparison().unwrap(),
                Comparison::new((idx % 6) as u32, expected, 0x10, 0x20)
            );
        }
        assert!(
            Argument {
                index: 6,
                value: 0,
                value_two: 0,
                op: "SCMP_CMP_EQ".into(),
            }
            .comparison()
            .is_err()
        );
        assert!(
            Argument {
                index: 0,
                value: 0,
                value_two: 0,
                op: "SCMP_CMP_UNKNOWN".into(),
            }
            .comparison()
            .is_err()
        );
    }

    #[test]
    fn decode_bpf_enforces_alignment_and_max_seccomp_insns() {
        assert!(decode_bpf(&[]).is_err());
        assert!(decode_bpf(&[0u8; 7]).is_err());
        assert!(decode_bpf(&vec![0u8; (MAX_SECCOMP_INSNS + 1) * 8]).is_err());

        let exact_max = vec![0u8; MAX_SECCOMP_INSNS * 8];
        assert_eq!(decode_bpf(&exact_max).unwrap().len(), MAX_SECCOMP_INSNS);

        let insn = 0x7fff_0000_0000_0006u64;
        assert_eq!(decode_bpf(&insn.to_le_bytes()).unwrap(), vec![insn]);
    }

    #[test]
    fn validates_policy_constraints_and_compiles_when_libseccomp_present() {
        for bad in [
            r#"{"defaultAction":"SCMP_ACT_ALLOW","flags":["SECCOMP_FILTER_FLAG_LOG"]}"#,
            r#"{"defaultAction":"SCMP_ACT_ALLOW","architectures":["SCMP_ARCH_AARCH64"]}"#,
            r#"{"defaultAction":"SCMP_ACT_ALLOW","syscalls":[{"names":[],"action":"SCMP_ACT_ERRNO"}]}"#,
            r#"{"defaultAction":"SCMP_ACT_ALLOW","syscalls":[{"names":["read"],"action":"SCMP_ACT_ERRNO","args":[
                {"index":0,"value":0,"op":"SCMP_CMP_EQ"},
                {"index":1,"value":0,"op":"SCMP_CMP_EQ"},
                {"index":2,"value":0,"op":"SCMP_CMP_EQ"},
                {"index":3,"value":0,"op":"SCMP_CMP_EQ"},
                {"index":4,"value":0,"op":"SCMP_CMP_EQ"},
                {"index":5,"value":0,"op":"SCMP_CMP_EQ"},
                {"index":0,"value":1,"op":"SCMP_CMP_NE"}
            ]}]}"#,
        ] {
            let policy: Policy = serde_json::from_str(bad).unwrap();
            assert!(policy.validate().is_err(), "{bad}");
        }

        let policy: Policy = serde_json::from_str(
            r#"{
                "defaultAction": "SCMP_ACT_ERRNO",
                "architectures": ["SCMP_ARCH_X86_64"],
                "syscalls": [
                    {
                        "names": ["read", "write"],
                        "action": "SCMP_ACT_ALLOW",
                        "args": [{"index": 0, "value": 3, "op": "SCMP_CMP_LT"}]
                    }
                ]
            }"#,
        )
        .unwrap();
        let validated = policy.validate().unwrap();
        assert_eq!(validated.default, 0x0005_0000 | libc::EPERM as u32);
        assert_eq!(validated.rules.len(), 1);

        // Run full BPF compilation whenever libseccomp.so.2 is available.
        if Compiler::load().is_ok() {
            let bpf = policy.compile().unwrap();
            assert!(!bpf.is_empty() && bpf.len() <= MAX_SECCOMP_INSNS);
        }
    }
}
