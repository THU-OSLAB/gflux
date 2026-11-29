//! The host implementation whose resources and streams init is consuming.
use crate::{mount, syscall};
use std::ffi::CStr;
use std::io;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Host {
    Linux,
    Uos,
}

impl Host {
    pub fn mount_export(self, tag: &str, target: &CStr, flags: u64) -> io::Result<()> {
        self.mount_export_node(tag, target, flags, false)
    }

    /// Mount a directory export, or the single file export the Linux transport
    /// publishes under `<tag>/file`.
    pub fn mount_export_node(
        self,
        tag: &str,
        target: &CStr,
        flags: u64,
        file: bool,
    ) -> io::Result<()> {
        if tag.is_empty()
            || !tag
                .bytes()
                .all(|byte| byte.is_ascii_alphanumeric() || b"-_".contains(&byte))
        {
            return Err(io::Error::other("invalid export identifier"));
        }
        match self {
            Self::Uos if file => Err(io::Error::other("file export requires Linux transport")),
            Self::Uos => mount::mount(
                Some(&syscall::string(tag)?),
                target,
                Some(c"virtiofs"),
                flags,
                None,
            ),
            Self::Linux => {
                let suffix = if file { "/file" } else { "" };
                let source = syscall::string(&format!("/gflux-exports/{tag}{suffix}"))?;
                mount::bind_mount(&source, target, flags)
            }
        }
    }
}
