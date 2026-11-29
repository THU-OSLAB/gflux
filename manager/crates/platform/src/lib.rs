//! Platform resources used by the manager and virtual machine controller.
#[cfg(target_os = "linux")]
pub mod cgroup;
pub mod console;
#[cfg(target_os = "linux")]
pub mod file_export;
#[cfg(target_os = "linux")]
pub mod hostfs;
#[cfg(target_os = "linux")]
pub mod oci_console;
#[cfg(target_os = "linux")]
pub mod stdio_bridge;
pub mod storage;
#[cfg(target_os = "linux")]
pub mod terminal_bridge;
#[cfg(target_os = "linux")]
pub mod vfio;

#[cfg(target_os = "linux")]
mod linux;
pub mod process;
#[cfg(windows)]
mod windows;

use std::io;
use std::process::{Command, ExitStatus};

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
    pub fn cpu_model(self) -> Option<&'static str> {
        match self {
            Self::Kvm => Some("host"),
            Self::Tcg => Some("max"),
            Self::Whpx => None,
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
/// Implementations own their process tree and reap children on Drop.
pub trait ManagedProcess {
    fn id(&self) -> u32;
    fn try_wait(&mut self) -> io::Result<Option<ExitStatus>>;
    fn stop(&mut self);
}
pub trait Platform: Sync {
    fn os(&self) -> Os;
    fn capabilities(&self) -> Capabilities;
    fn storage_backend(&self) -> Option<&dyn crate::storage::StorageBackend>;
    fn console_backend(&self) -> Option<&dyn crate::console::ConsoleBackend>;
    fn check_vm_support(&self, accelerator: Accelerator) -> io::Result<()>;
    fn qemu_binary(&self) -> &'static str;
    fn spawn(
        &self,
        command: &mut Command,
        private_group: bool,
    ) -> io::Result<Box<dyn ManagedProcess>>;
    fn pin_thread(&self, thread_id: u32, cpu: usize) -> io::Result<()>;
}
impl ManagedProcess for process::OwnedChild {
    fn id(&self) -> u32 {
        self.id()
    }
    fn try_wait(&mut self) -> io::Result<Option<ExitStatus>> {
        self.try_wait()
    }
    fn stop(&mut self) {
        self.stop()
    }
}
pub fn current() -> &'static dyn Platform {
    #[cfg(target_os = "linux")]
    {
        &linux::BACKEND
    }
    #[cfg(windows)]
    {
        &windows::BACKEND
    }
}
#[cfg(not(any(target_os = "linux", windows)))]
compile_error!(
    "this OS needs a Platform implementation; first supported platforms are Linux and Windows"
);
