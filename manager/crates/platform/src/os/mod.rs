//! Host platform primitives.
pub(crate) mod linux;
pub use linux::*;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Accelerator {
    Kvm,
    Tcg,
}
impl Accelerator {
    pub fn parse(value: &str) -> Result<Self, String> {
        match value {
            "kvm" => Ok(Self::Kvm),
            "tcg" => Ok(Self::Tcg),
            _ => Err(format!(
                "unsupported accelerator {value:?}; expected kvm or tcg"
            )),
        }
    }
    pub fn name(self) -> &'static str {
        match self {
            Self::Kvm => "kvm",
            Self::Tcg => "tcg",
        }
    }
}

/// QEMU binary used for virtual machine launches.
pub const QEMU_BINARY: &str = "qemu-system-x86_64";

/// Quote argv so it can be pasted into the host shell. Informational only.
pub fn display_command(args: &[String]) -> String {
    args.iter()
        .map(|arg| {
            if !arg.is_empty()
                && arg
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b"-_./,=".contains(&b))
            {
                arg.clone()
            } else {
                format!("'{}'", arg.replace('\'', "'\\''"))
            }
        })
        .collect::<Vec<_>>()
        .join(" ")
}
