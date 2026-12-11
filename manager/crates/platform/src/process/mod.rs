//! OS-neutral process ownership and signal contract.
use std::io;
use std::process::ExitStatus;

use async_trait::async_trait;
#[cfg(target_os = "linux")]
pub use rustix::process::Signal;

/// Implementations own their process tree and reap children on Drop.
#[async_trait]
pub trait ManagedProcess: Send {
    fn id(&self) -> u32;
    fn try_wait(&mut self) -> io::Result<Option<ExitStatus>>;
    async fn wait_exit(&mut self) -> io::Result<ExitStatus>;
    async fn stop(&mut self);
}

#[cfg(target_os = "linux")]
pub use crate::os::linux::{OwnedChild, ProcessIdentity, Signals};
#[cfg(windows)]
pub use crate::os::windows::{OwnedChild, Signal, Signals};
