//! Authorized export policy shared by storage providers.
//! A session owns export daemons and must outlive its VM.
use std::path::PathBuf;

use serde::Deserialize;

mod manifest;
pub mod tree;
mod virtiofsd;

pub use manifest::{Manifest, validate_cache_aliases};
pub use virtiofsd::VirtiofsSession;
#[derive(Clone, Copy, Debug, Default, Deserialize, PartialEq)]
#[serde(rename_all = "snake_case")]
pub enum Cache {
    /// Concurrent host/guest writers; no cached-data promise.
    #[default]
    Mutable,
    /// The VM is the sole writer for the export lifetime.
    Exclusive,
    /// Read-only publication whose backing files remain unchanged.
    Immutable,
}
fn default_read_only() -> bool {
    true
}
fn default_epoch() -> u64 {
    1
}
#[derive(Clone, Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Export {
    pub tag: String,
    pub source: PathBuf,
    #[serde(default = "default_read_only")]
    pub read_only: bool,
    #[serde(default)]
    pub recursive: bool,
    #[serde(default)]
    pub cache: Cache,
    #[serde(default = "default_epoch")]
    pub epoch: u64,
}
