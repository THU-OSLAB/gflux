//! Host CPU placement. One host thread owns each selected host CPU.
use std::collections::BTreeSet;
use std::io;

fn cpu_set_contains(set: &libc::cpu_set_t, cpu: usize) -> bool {
    // SAFETY: `cpu < CPU_SETSIZE` guarantees an in-bounds read of `set`.
    cpu < libc::CPU_SETSIZE as usize && unsafe { libc::CPU_ISSET(cpu, set) }
}

/// Check that `cpus` names distinct CPUs in this process's affinity set.
pub fn validate(cpus: &[u32]) -> io::Result<()> {
    let mut set: libc::cpu_set_t;
    // SAFETY: `cpu_set_t` is POD and sized accurately for `sched_getaffinity`.
    let result = unsafe {
        set = std::mem::zeroed();
        libc::sched_getaffinity(0, std::mem::size_of_val(&set), &mut set)
    };
    if result != 0 {
        return Err(io::Error::last_os_error());
    }
    let mut seen = BTreeSet::new();
    for &cpu in cpus {
        if !cpu_set_contains(&set, cpu as usize) || !seen.insert(cpu) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "host CPU is repeated or lies outside the affinity set",
            ));
        }
    }
    Ok(())
}

/// Pin the calling host thread to `cpu`, which `validate` accepted.
pub fn bind_current(cpu: usize) -> io::Result<()> {
    if cpu >= libc::CPU_SETSIZE as usize {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("host CPU {cpu} exceeds CPU_SETSIZE ({})", libc::CPU_SETSIZE),
        ));
    }
    let mut set: libc::cpu_set_t;
    // SAFETY: `cpu < CPU_SETSIZE` was verified above; `set` is an owned POD `cpu_set_t`.
    let result = unsafe {
        set = std::mem::zeroed();
        libc::CPU_SET(cpu, &mut set);
        libc::sched_setaffinity(0, std::mem::size_of_val(&set), &set)
    };
    if result != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_repeated_and_foreign_cpus() {
        let mut set: libc::cpu_set_t;
        unsafe {
            set = std::mem::zeroed();
            libc::sched_getaffinity(0, std::mem::size_of_val(&set), &mut set);
        }
        let own = (0..libc::CPU_SETSIZE as u32)
            .find(|&cpu| cpu_set_contains(&set, cpu as usize))
            .unwrap();
        validate(&[own]).unwrap();
        assert!(validate(&[own, own]).is_err());
        assert!(validate(&[libc::CPU_SETSIZE as u32]).is_err());
        assert!(bind_current(libc::CPU_SETSIZE as usize).is_err());
    }
}
