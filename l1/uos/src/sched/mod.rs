//! Pinned L1 workers and their instance dispatch policy.
pub(crate) mod context;
mod core;
mod policy;
pub(crate) use core::{
    current, entries, get, install, local_entries, remote_current, select, slot,
};
pub(crate) use policy::{idle, preempt_for_pending, stats_snapshot, stop};

pub(crate) use core::{
    boot_active, boot_endpoint, boot_local, boot_returns, remote_boot_endpoint, stats, tlb_mailbox,
};
