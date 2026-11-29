//! OS-neutral process ownership contract.
use std::io;
use std::process::ExitStatus;

/// Implementations own their process tree and reap children on Drop.
pub trait ManagedProcess {
    fn id(&self) -> u32;
    fn try_wait(&mut self) -> io::Result<Option<ExitStatus>>;
    fn stop(&mut self);
}

#[cfg(target_os = "linux")]
pub use crate::os::linux::{
    OwnedChild, ProcessIdentity, install_signals, interrupted, take_resize, take_signal,
};
#[cfg(windows)]
pub use crate::os::windows::{OwnedChild, install_signals, interrupted, take_resize, take_signal};

impl ManagedProcess for OwnedChild {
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
