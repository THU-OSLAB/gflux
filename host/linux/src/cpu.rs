//! Host CPU placement. One host thread owns each selected host CPU.
use std::collections::BTreeSet;
use std::io;

/// Check that `cpus` names distinct CPUs in this process's affinity set.
pub fn validate(cpus: &[u32]) -> io::Result<()> {
    let mut set: libc::cpu_set_t = unsafe { std::mem::zeroed() };
    if unsafe { libc::sched_getaffinity(0, std::mem::size_of_val(&set), &mut set) } != 0 {
        return Err(io::Error::last_os_error());
    }
    let mut seen = BTreeSet::new();
    for &cpu in cpus {
        let allowed = (cpu as usize) < libc::CPU_SETSIZE as usize
            && unsafe { libc::CPU_ISSET(cpu as usize, &set) };
        if !allowed || !seen.insert(cpu) {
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
    let mut set: libc::cpu_set_t = unsafe { std::mem::zeroed() };
    unsafe {
        libc::CPU_SET(cpu, &mut set);
        if libc::sched_setaffinity(0, std::mem::size_of_val(&set), &set) != 0 {
            return Err(io::Error::last_os_error());
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_repeated_and_foreign_cpus() {
        let mut set: libc::cpu_set_t = unsafe { std::mem::zeroed() };
        unsafe { libc::sched_getaffinity(0, std::mem::size_of_val(&set), &mut set) };
        let own = (0..libc::CPU_SETSIZE as u32)
            .find(|&cpu| unsafe { libc::CPU_ISSET(cpu as usize, &set) })
            .unwrap();
        validate(&[own]).unwrap();
        assert!(validate(&[own, own]).is_err());
        assert!(validate(&[libc::CPU_SETSIZE as u32]).is_err());
    }
}
