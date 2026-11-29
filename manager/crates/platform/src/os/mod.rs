//! The platform contract and its per-OS implementations.
#[cfg(target_os = "linux")]
pub(crate) mod linux;
#[cfg(windows)]
pub(crate) mod windows;

#[cfg(target_os = "linux")]
pub use linux::*;
#[cfg(windows)]
pub use windows::*;

use crate::process::ManagedProcess;
use std::io;
use std::process::Command;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Os {
    Linux,
    Windows,
}
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Accelerator {
    Kvm,
    Whpx,
    Tcg,
}
impl Accelerator {
    pub fn parse(value: &str) -> Result<Self, String> {
        match value {
            "kvm" => Ok(Self::Kvm),
            "whpx" => Ok(Self::Whpx),
            "tcg" => Ok(Self::Tcg),
            _ => Err(format!(
                "unsupported accelerator {value:?}; expected kvm, whpx or tcg"
            )),
        }
    }
    pub fn name(self) -> &'static str {
        match self {
            Self::Kvm => "kvm",
            Self::Whpx => "whpx",
            Self::Tcg => "tcg",
        }
    }
}
#[derive(Clone, Copy, Debug)]
pub struct Capabilities {
    pub accelerators: &'static [Accelerator],
    pub default_accelerator: Accelerator,
    pub exact_cpu_affinity: bool,
    pub oci: bool,
    pub virtiofs: bool,
    pub bridged_terminal: bool,
}
pub trait Platform: Sync {
    fn os(&self) -> Os;
    fn capabilities(&self) -> Capabilities;
    fn storage_provider(&self) -> Option<&dyn crate::exports::StorageProvider>;
    fn console_provider(&self) -> Option<&dyn crate::console::ConsoleProvider>;
    fn check_vm_support(&self, accelerator: Accelerator) -> io::Result<()>;
    fn qemu_binary(&self) -> &'static str;
    fn spawn(
        &self,
        command: &mut Command,
        private_group: bool,
    ) -> io::Result<Box<dyn ManagedProcess>>;
    fn pin_thread(&self, thread_id: u32, cpu: usize) -> io::Result<()>;
}
pub fn current() -> &'static dyn Platform {
    #[cfg(target_os = "linux")]
    {
        &linux::PLATFORM
    }
    #[cfg(windows)]
    {
        &windows::PLATFORM
    }
}
#[cfg(not(any(target_os = "linux", windows)))]
compile_error!(
    "this OS needs a Platform implementation; first supported platforms are Linux and Windows"
);

/// Quote argv so it can be pasted into the host shell. Informational only.
pub fn display_command(args: &[String]) -> String {
    #[cfg(windows)]
    {
        format!(
            "& {}",
            args.iter()
                .map(|arg| format!("'{}'", arg.replace('\'', "''")))
                .collect::<Vec<_>>()
                .join(" ")
        )
    }
    #[cfg(unix)]
    {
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
}
