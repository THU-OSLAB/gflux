//! VM CPUs and their instance dispatch policy.
mod core;
pub(crate) use core::{boot_active, boot_endpoint, remote_boot_endpoint, tlb_mailbox};
pub(crate) use core::{current, entries, install, local_entries, remote_current};
