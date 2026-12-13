//! Linux credentials are applied before resource ceilings and exec.
use crate::syscall::check;
use gflux_abi::launch::Capabilities;
use rustix::thread::{
    CapabilitySet, Gid, Uid, capabilities, capability_is_in_ambient_set,
    capability_is_in_bounding_set, clear_ambient_capability_set,
    configure_capability_in_ambient_set, remove_capability_from_bounding_set, set_capabilities,
    set_keep_capabilities, set_thread_gid, set_thread_uid,
};
use std::io;

fn capability(cap: u32) -> CapabilitySet {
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
    if policy.present & (1 << 3) != 0 {
        let mut value = capabilities(None).map_err(sets_error)?;
        value.inheritable = CapabilitySet::from_bits_retain(policy.masks[3]);
        set_capabilities(None, value).map_err(sets_error)?;
    }
    if policy.present & 1 != 0 {
        for cap in 0..=40 {
            if policy.masks[0] & (1u64 << cap) == 0 {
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
    // SAFETY: groups is a live slice of gid_t values for the duration of the call.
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
    if policy.present & (1 << 1) != 0 {
        value.permitted = CapabilitySet::from_bits_retain(policy.masks[1]);
    }
    if policy.present & (1 << 2) != 0 {
        value.effective = CapabilitySet::from_bits_retain(policy.masks[2]);
    }
    if policy.present & (1 << 3) != 0 {
        value.inheritable = CapabilitySet::from_bits_retain(policy.masks[3]);
    }
    set_capabilities(None, value).map_err(sets_error)?;
    if uid != 0 {
        set_keep_capabilities(false).map_err(prctl_error)?;
    }
    if policy.present & (1 << 4) != 0 {
        clear_ambient_capability_set().map_err(prctl_error)?;
        for cap in 0..=40 {
            if policy.masks[4] & (1u64 << cap) != 0 {
                configure_capability_in_ambient_set(capability(cap), true).map_err(prctl_error)?;
            }
        }
    }
    let value = capabilities(None).map_err(sets_error)?;
    let mut observed = [0u64; 5];
    observed[1] = value.permitted.bits();
    observed[2] = value.effective.bits();
    observed[3] = value.inheritable.bits();
    for cap in 0..=40 {
        if capability_is_in_bounding_set(capability(cap)).map_err(prctl_error)? {
            observed[0] |= 1u64 << cap;
        }
        if capability_is_in_ambient_set(capability(cap)).map_err(prctl_error)? {
            observed[4] |= 1u64 << cap;
        }
    }
    for (set, actual) in observed.iter().enumerate() {
        if policy.present & (1 << set) != 0 && *actual != policy.masks[set] {
            return Err(io::Error::other("capability verification failed"));
        }
    }
    Ok(())
}
