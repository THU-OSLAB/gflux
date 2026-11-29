//! Linux credentials are applied before resource ceilings and exec.
use crate::syscall::check;
use gflux_abi::launch::Capabilities;
use std::io;

#[repr(C)]
struct Header {
    version: u32,
    pid: i32,
}
#[repr(C)]
#[derive(Clone, Copy, Default)]
struct Data {
    effective: u32,
    permitted: u32,
    inheritable: u32,
}

fn data(write: bool, value: &mut [Data; 2]) -> io::Result<()> {
    let header = Header {
        version: 0x20080522,
        pid: 0,
    };
    check(
        unsafe {
            libc::syscall(
                if write {
                    libc::SYS_capset
                } else {
                    libc::SYS_capget
                },
                &header,
                value.as_mut_ptr(),
            )
        },
        "capability sets",
    )?;
    Ok(())
}

fn prctl(option: i32, first: u64, second: u64) -> io::Result<i32> {
    Ok(check(
        unsafe {
            libc::prctl(
                option,
                first as libc::c_ulong,
                second as libc::c_ulong,
                0u64,
                0u64,
            )
        } as _,
        "capability prctl",
    )? as i32)
}

pub fn prepare(policy: &Capabilities, uid: u32) -> io::Result<()> {
    if policy.present == 0 {
        return Ok(());
    }
    if policy.present & (1 << 3) != 0 {
        let mut value = [Data::default(); 2];
        data(false, &mut value)?;
        for (index, entry) in value.iter_mut().enumerate() {
            entry.inheritable = (policy.masks[3] >> (index * 32)) as u32;
        }
        data(true, &mut value)?;
    }
    if policy.present & 1 != 0 {
        for cap in 0..=40 {
            if policy.masks[0] & (1 << cap) == 0 {
                prctl(libc::PR_CAPBSET_DROP, cap, 0)?;
            }
        }
    }
    if uid != 0 {
        prctl(libc::PR_SET_KEEPCAPS, 1, 0)?;
    }
    Ok(())
}

/// Switch to the workload identity after capabilities were prepared.
pub fn set_identity(uid: u32, gid: u32, groups: &[u32]) -> io::Result<()> {
    check(
        unsafe { libc::setgroups(groups.len(), groups.as_ptr()) } as _,
        "supplementary groups",
    )?;
    check(unsafe { libc::setgid(gid) } as _, "application gid")?;
    check(unsafe { libc::setuid(uid) } as _, "application uid")?;
    Ok(())
}

/// Apply the workload umask after its capability sets are final.
pub fn set_umask(mask: u32) {
    unsafe {
        libc::umask(mask);
    }
}

pub fn apply(policy: &Capabilities, uid: u32) -> io::Result<()> {
    if policy.present == 0 {
        return Ok(());
    }
    let mut value = [Data::default(); 2];
    data(false, &mut value)?;
    for (index, entry) in value.iter_mut().enumerate() {
        let mask = |set| (policy.masks[set] >> (index * 32)) as u32;
        if policy.present & (1 << 1) != 0 {
            entry.permitted = mask(1);
        }
        if policy.present & (1 << 2) != 0 {
            entry.effective = mask(2);
        }
        if policy.present & (1 << 3) != 0 {
            entry.inheritable = mask(3);
        }
    }
    data(true, &mut value)?;
    if uid != 0 {
        prctl(libc::PR_SET_KEEPCAPS, 0, 0)?;
    }
    if policy.present & (1 << 4) != 0 {
        prctl(libc::PR_CAP_AMBIENT, libc::PR_CAP_AMBIENT_CLEAR_ALL as _, 0)?;
        for cap in 0..=40 {
            if policy.masks[4] & (1 << cap) != 0 {
                prctl(libc::PR_CAP_AMBIENT, libc::PR_CAP_AMBIENT_RAISE as _, cap)?;
            }
        }
    }
    data(false, &mut value)?;
    let mut observed = [0u64; 5];
    for (index, entry) in value.iter().enumerate() {
        observed[1] |= (entry.permitted as u64) << (index * 32);
        observed[2] |= (entry.effective as u64) << (index * 32);
        observed[3] |= (entry.inheritable as u64) << (index * 32);
    }
    for cap in 0..=40 {
        if prctl(libc::PR_CAPBSET_READ, cap, 0)? != 0 {
            observed[0] |= 1 << cap;
        }
        if prctl(libc::PR_CAP_AMBIENT, libc::PR_CAP_AMBIENT_IS_SET as _, cap)? != 0 {
            observed[4] |= 1 << cap;
        }
    }
    for (set, actual) in observed.iter().enumerate() {
        if policy.present & (1 << set) != 0 && *actual != policy.masks[set] {
            return Err(io::Error::other("capability verification failed"));
        }
    }
    Ok(())
}
