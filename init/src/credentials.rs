//! Linux credentials are applied before resource ceilings and exec.
use crate::syscall::check;
use gflux_abi::launch::{CAP_COUNT, CAP_SETS, Capabilities};
use rustix::thread::{
    CapabilitySet, Gid, Uid, capabilities, capability_is_in_ambient_set,
    capability_is_in_bounding_set, clear_ambient_capability_set,
    configure_capability_in_ambient_set, remove_capability_from_bounding_set, set_capabilities,
    set_keep_capabilities, set_thread_gid, set_thread_uid,
};
use std::io;

fn capability(cap: usize) -> CapabilitySet {
    CapabilitySet::from_bits_retain(1u64 << cap)
}

fn sets_error(error: rustix::io::Errno) -> io::Error {
    io::Error::other(format!("capability sets: {error}"))
}

fn prctl_error(error: rustix::io::Errno) -> io::Error {
    io::Error::other(format!("capability prctl: {error}"))
}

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
        for cap in 0..CAP_COUNT {
            if mask & (1u64 << cap) == 0 {
                remove_capability_from_bounding_set(capability(cap)).map_err(prctl_error)?;
            }
        }
    }
    if uid != 0 {
        set_keep_capabilities(true).map_err(prctl_error)?;
    }
    Ok(())
}

/// Switch to the workload identity after capabilities were prepared.
pub fn set_identity(uid: u32, gid: u32, groups: &[u32]) -> io::Result<()> {
    let result = unsafe { libc::setgroups(groups.len(), groups.as_ptr()) };
    check(result as _, "supplementary groups")?;
    set_thread_gid(Gid::from_raw_unchecked(gid))
        .map_err(|error| io::Error::other(format!("application gid: {error}")))?;
    set_thread_uid(Uid::from_raw_unchecked(uid))
        .map_err(|error| io::Error::other(format!("application uid: {error}")))?;
    Ok(())
}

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
        for cap in 0..CAP_COUNT {
            if mask & (1u64 << cap) != 0 {
                configure_capability_in_ambient_set(capability(cap), true).map_err(prctl_error)?;
            }
        }
    }
    let value = capabilities(None).map_err(sets_error)?;
    let mut observed = [0u64; CAP_SETS];
    observed[Capabilities::PERMITTED] = value.permitted.bits();
    observed[Capabilities::EFFECTIVE] = value.effective.bits();
    observed[Capabilities::INHERITABLE] = value.inheritable.bits();
    for cap in 0..CAP_COUNT {
        if capability_is_in_bounding_set(capability(cap)).map_err(prctl_error)? {
            observed[Capabilities::BOUNDING] |= 1u64 << cap;
        }
        if capability_is_in_ambient_set(capability(cap)).map_err(prctl_error)? {
            observed[Capabilities::AMBIENT] |= 1u64 << cap;
        }
    }
    for (set, actual) in observed.into_iter().enumerate() {
        if let Some(expected) = policy.mask(set)
            && expected != actual
        {
            return Err(io::Error::other(format!(
                "capability set {set}: expected {expected:#x}, got {actual:#x}"
            )));
        }
    }
    Ok(())
}
