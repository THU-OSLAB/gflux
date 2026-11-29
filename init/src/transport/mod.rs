//! Transport-specific stream and control-channel implementations.
mod linux;
mod uos;

pub use linux::raw_wait;
pub use uos::{ports, stream_wait, terminal_device, terminal_wait};
