//! OCI runtime lifecycle for the host Linux implementation.
//!
//! The containerd runc-v2 shim invokes the binary once per lifecycle command,
//! so every operation reloads the container description from the runtime root
//! and holds the per-container directory lock while it runs.
mod commands;
mod containerd;
mod exec;
mod member;
mod options;
mod ownership;
mod recovery;
mod signal;
mod state;
mod transition;

pub use commands::run;
