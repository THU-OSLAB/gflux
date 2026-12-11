//! Authorized export policy shared by storage providers.
//! A session owns export daemons and must outlive its VM.
use std::io;
use std::path::{Path, PathBuf};

use async_trait::async_trait;
use serde::Deserialize;

#[cfg(target_os = "linux")]
mod manifest;
#[cfg(target_os = "linux")]
pub mod tree;
#[cfg(target_os = "linux")]
mod virtiofsd;

#[cfg(target_os = "linux")]
pub use manifest::{Manifest, validate_cache_aliases};
#[cfg(target_os = "linux")]
pub use virtiofsd::VirtioFs;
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
pub struct StorageRequest<'a> {
    pub exports: &'a [Export],
    pub host_cpu: Option<usize>,
    pub executable: &'a Path,
    pub quiet: bool,
}
#[async_trait]
pub trait StorageSession: Send {
    fn runtime(&self) -> &Path;
    fn qemu_args(&self, memory: &str) -> Vec<String>;
    fn check(&mut self) -> io::Result<()>;
    async fn shutdown(&mut self);
}
#[async_trait]
pub trait StorageProvider: Sync {
    async fn start(&self, request: StorageRequest<'_>) -> io::Result<Box<dyn StorageSession>>;
}
