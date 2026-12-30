//! Workload UID/GID identity and Linux capability application before exec.
use crate::syscall::check;
use gflux_abi::launch::{CAP_COUNT, Capabilities};
use rustix::thread::{
    CapabilitySet, Gid, Uid, capabilities, capability_is_in_ambient_set,
    capability_is_in_bounding_set, clear_ambient_capability_set,
    configure_capability_in_ambient_set, remove_capability_from_bounding_set, set_capabilities,
    set_keep_capabilities, set_thread_gid, set_thread_uid,
};
use std::io;

const ALL_CAP_BITS: u64 = (1u64 << CAP_COUNT) - 1;

fn capability(cap: usize) -> CapabilitySet {
    CapabilitySet::from_bits_retain(1u64 << cap)
}

fn sets_error(error: rustix::io::Errno) -> io::Error {
    io::Error::other(format!("capability sets: {error}"))
}

fn prctl_error(error: rustix::io::Errno) -> io::Error {
    io::Error::other(format!("capability prctl: {error}"))
}

fn for_each_cap(mut mask: u64, mut f: impl FnMut(usize) -> io::Result<()>) -> io::Result<()> {
    while mask != 0 {
        let cap = mask.trailing_zeros() as usize;
        mask &= mask - 1;
        f(cap)?;
    }
    Ok(())
}

fn check_set(set: usize, expected: u64, actual: u64) -> io::Result<()> {
    if expected != actual {
        return Err(io::Error::other(format!(
            "capability set {set}: expected {expected:#x}, got {actual:#x}"
        )));
    }
    Ok(())
}

fn verify_prctl_set(
    policy: &Capabilities,
    set: usize,
    probe: impl Fn(CapabilitySet) -> rustix::io::Result<bool>,
) -> io::Result<()> {
    let Some(expected) = policy.mask(set) else {
        return Ok(());
    };
    if expected == 0 {
        return Ok(());
    }
    let mut actual = 0u64;
    for_each_cap(expected, |cap| {
        if probe(capability(cap)).map_err(prctl_error)? {
            actual |= 1u64 << cap;
        }
        Ok(())
    })?;
    check_set(set, expected, actual)
}

/// Install inheritable/bounding caps and keep-caps while still running as root,
/// prior to switching UID/GID in [`set_identity`].
pub fn prepare(policy: &Capabilities, uid: u32) -> io::Result<()> {
    if policy.present == 0 {
        return Ok(());
    }
    if let Some(mask) = policy.mask(Capabilities::INHERITABLE) {
        let mut value = capabilities(None).map_err(sets_error)?;
        value.inheritable = CapabilitySet::from_bits_retain(mask);
        set_capabilities(None, value).map_err(sets_error)?;
    }
    if let Some(mask) = policy.mask(Capabilities::BOUNDING) {
        for_each_cap(!mask & ALL_CAP_BITS, |cap| {
            remove_capability_from_bounding_set(capability(cap)).map_err(prctl_error)
        })?;
    }
    if uid != 0 {
        set_keep_capabilities(true).map_err(prctl_error)?;
    }
    Ok(())
}

/// Switch to the workload supplementary groups, GID, and UID after [`prepare`].
pub fn set_identity(uid: u32, gid: u32, groups: &[u32]) -> io::Result<()> {
    // SAFETY: `groups` is a valid slice of `groups.len()` `gid_t` entries for this call.
    let result = unsafe { libc::setgroups(groups.len(), groups.as_ptr()) };
    check(result as _, "supplementary groups")?;
    set_thread_gid(Gid::from_raw_unchecked(gid))
        .map_err(|error| io::Error::other(format!("application gid: {error}")))?;
    set_thread_uid(Uid::from_raw_unchecked(uid))
        .map_err(|error| io::Error::other(format!("application uid: {error}")))?;
    Ok(())
}

/// Install final permitted/effective/inheritable/ambient capability sets and
/// verify every explicitly configured set took effect.
pub fn apply(policy: &Capabilities, uid: u32) -> io::Result<()> {
    if policy.present == 0 {
        return Ok(());
    }
    let mut value = capabilities(None).map_err(sets_error)?;
    if let Some(mask) = policy.mask(Capabilities::PERMITTED) {
        value.permitted = CapabilitySet::from_bits_retain(mask);
    }
    if let Some(mask) = policy.mask(Capabilities::EFFECTIVE) {
        value.effective = CapabilitySet::from_bits_retain(mask);
    }
    if let Some(mask) = policy.mask(Capabilities::INHERITABLE) {
        value.inheritable = CapabilitySet::from_bits_retain(mask);
    }
    set_capabilities(None, value).map_err(sets_error)?;
    if uid != 0 {
        set_keep_capabilities(false).map_err(prctl_error)?;
    }
    if let Some(mask) = policy.mask(Capabilities::AMBIENT) {
        clear_ambient_capability_set().map_err(prctl_error)?;
        for_each_cap(mask, |cap| {
            configure_capability_in_ambient_set(capability(cap), true).map_err(prctl_error)
        })?;
    }
    if policy.mask(Capabilities::PERMITTED).is_some()
        || policy.mask(Capabilities::EFFECTIVE).is_some()
        || policy.mask(Capabilities::INHERITABLE).is_some()
    {
        let value = capabilities(None).map_err(sets_error)?;
        for (set, actual) in [
            (Capabilities::PERMITTED, value.permitted.bits()),
            (Capabilities::EFFECTIVE, value.effective.bits()),
            (Capabilities::INHERITABLE, value.inheritable.bits()),
        ] {
            if let Some(expected) = policy.mask(set) {
                check_set(set, expected, actual)?;
            }
        }
    }
    // Zero bits in BOUNDING were dropped in `prepare` and AMBIENT was cleared
    // above; probe only requested 1-bits to catch ungranted caps without
    // scanning all 41 bits unconditionally on every launch.
    verify_prctl_set(policy, Capabilities::BOUNDING, |c| {
        capability_is_in_bounding_set(c)
    })?;
    verify_prctl_set(policy, Capabilities::AMBIENT, |c| {
        capability_is_in_ambient_set(c)
    })?;
    Ok(())
}
