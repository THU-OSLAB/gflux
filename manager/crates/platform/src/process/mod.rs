//! Process ownership and signal types for Linux.
pub use rustix::process::Signal;

pub use crate::os::linux::{OwnedChild, ProcessIdentity, Signals};
