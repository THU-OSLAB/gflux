//! Logical-to-host CPU placement. One host thread owns each selected host CPU.
use std::collections::BTreeSet;
use std::io;

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Placement {
    cpus: Vec<usize>,
}

impl Placement {
    pub fn parse(value: &str, capacity: usize) -> io::Result<Self> {
        let mut cpus = Vec::new();
        let mut seen = BTreeSet::new();
        for item in value.split(',') {
            let (start, end) = match item.split_once('-') {
                Some((start, end)) => (number(start)?, number(end)?),
                None => {
                    let cpu = number(item)?;
                    (cpu, cpu)
                }
            };
            if start > end || end >= libc::CPU_SETSIZE as usize || end - start >= capacity {
                return Err(invalid("CPU range exceeds the runtime capacity"));
            }
            for cpu in start..=end {
                if !seen.insert(cpu) || cpus.len() == capacity {
                    return Err(invalid("duplicate CPU or runtime capacity exceeded"));
                }
                cpus.push(cpu);
            }
        }
        if cpus.is_empty() {
            return Err(invalid("no runtime CPUs selected"));
        }
        Ok(Self { cpus })
    }

    pub fn allowed(count: usize, capacity: usize) -> io::Result<Self> {
        if count == 0 || count > capacity {
            return Err(invalid("invalid runtime CPU count"));
        }
        let cpus: Vec<_> = allowed_cpus()?.into_iter().take(count).collect();
        if cpus.len() != count {
            return Err(invalid("not enough CPUs in the host affinity set"));
        }
        Ok(Self { cpus })
    }

    pub fn validate_allowed(&self) -> io::Result<()> {
        let allowed = allowed_cpus()?;
        if self.cpus.iter().any(|cpu| !allowed.contains(cpu)) {
            return Err(invalid("runtime CPU lies outside the host affinity set"));
        }
        Ok(())
    }

    pub fn cpus(&self) -> &[usize] {
        &self.cpus
    }
}

pub fn bind_current(cpu: usize) -> io::Result<()> {
    if cpu >= libc::CPU_SETSIZE as usize {
        return Err(invalid("host CPU exceeds the affinity ABI"));
    }
    let mut set: libc::cpu_set_t = unsafe { std::mem::zeroed() };
    unsafe {
        libc::CPU_ZERO(&mut set);
        libc::CPU_SET(cpu, &mut set);
        if libc::sched_setaffinity(0, std::mem::size_of_val(&set), &set) != 0 {
            return Err(io::Error::last_os_error());
        }
    }
    Ok(())
}

fn allowed_cpus() -> io::Result<BTreeSet<usize>> {
    let mut set: libc::cpu_set_t = unsafe { std::mem::zeroed() };
    if unsafe { libc::sched_getaffinity(0, std::mem::size_of_val(&set), &mut set) } != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok((0..libc::CPU_SETSIZE as usize)
        .filter(|cpu| unsafe { libc::CPU_ISSET(*cpu, &set) })
        .collect())
}

fn number(value: &str) -> io::Result<usize> {
    if value.is_empty() || !value.bytes().all(|byte| byte.is_ascii_digit()) {
        return Err(invalid("invalid CPU number"));
    }
    value.parse().map_err(|_| invalid("CPU number overflow"))
}

fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn preserves_logical_cpu_order_and_ranges() {
        assert_eq!(Placement::parse("6,2-4", 4).unwrap().cpus(), &[6, 2, 3, 4]);
    }

    #[test]
    fn rejects_aliases_and_unbounded_ranges() {
        for value in ["", "1,1", "2-1", "0-999999999", "1,", "+1", "1-2-3"] {
            assert!(Placement::parse(value, 4).is_err(), "{value}");
        }
        assert!(Placement::parse("1,2", 1).is_err());
    }

    #[test]
    fn default_placement_respects_process_affinity() {
        let placement = Placement::allowed(1, 4).unwrap();
        placement.validate_allowed().unwrap();
        assert_eq!(placement.cpus().len(), 1);
    }
}
