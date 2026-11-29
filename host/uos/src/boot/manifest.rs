//! Deployment descriptions are independent of the number of ELF seed modules.
//! The BSP validates the complete manifest before publishing any instance.
use crate::boot::cpu_assignment::{CpuAssignment, host_cpu_mask};

pub const MAGIC: &str = "GFLUX_INSTANCES_V1\n";
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct InstanceSpec {
    pub seed: usize,
    pub cpus: u64,
    pub shared: bool,
    pub pci: [u64; 4],
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum ManifestError {
    Header,
    Empty,
    Field,
    Seed,
    Cpus,
    MixedMode,
    Pci,
}

pub fn specs(
    text: &str,
    seeds: usize,
) -> Result<impl Iterator<Item = InstanceSpec> + '_, ManifestError> {
    let body = text.strip_prefix(MAGIC).ok_or(ManifestError::Header)?;
    let mut count = 0;
    let mut mode = None;
    for line in body.lines().filter(|line| !line.trim().is_empty()) {
        let spec = parse(line, seeds)?;
        if mode.is_some_and(|old| old != spec.shared) {
            return Err(ManifestError::MixedMode);
        }
        mode = Some(spec.shared);
        count += 1;
    }
    if count == 0 {
        return Err(ManifestError::Empty);
    }
    Ok(body
        .lines()
        .filter(|line| !line.trim().is_empty())
        .map(move |line| parse(line, seeds).unwrap()))
}

fn parse(line: &str, seeds: usize) -> Result<InstanceSpec, ManifestError> {
    let (mut seed, mut cpus, mut shared, mut pci) = (None, None, None, None);
    for part in line.split_ascii_whitespace() {
        if let Some(value) = part.strip_prefix("seed=") {
            if seed.is_some() {
                return Err(ManifestError::Field);
            }
            seed = Some(value.parse::<usize>().map_err(|_| ManifestError::Seed)?);
        } else if let Some(value) = part.strip_prefix("cpus=") {
            if cpus.is_some() {
                return Err(ManifestError::Field);
            }
            cpus = Some(host_cpu_mask(value).map_err(|_| ManifestError::Cpus)?);
        } else if let Some(value) = part.strip_prefix("mode=") {
            if shared.is_some() {
                return Err(ManifestError::Field);
            }
            shared = Some(match value {
                "fixed" => false,
                "shared" => true,
                _ => return Err(ManifestError::Field),
            });
        } else if let Some(value) = part.strip_prefix("pci=") {
            if pci.is_some() {
                return Err(ManifestError::Field);
            }
            let mut devices = [0_u64; 4];
            for item in value.split(',').filter(|v| !v.is_empty()) {
                let bdf = u8::from_str_radix(item.strip_prefix("0x").unwrap_or(item), 16)
                    .map_err(|_| ManifestError::Pci)?;
                let at = usize::from(bdf / 64);
                let bit = 1_u64 << (bdf % 64);
                if devices[at] & bit != 0 {
                    return Err(ManifestError::Pci);
                }
                devices[at] |= bit;
            }
            pci = Some(devices);
        } else {
            return Err(ManifestError::Field);
        }
    }
    let seed = seed.ok_or(ManifestError::Seed)?;
    if seed >= seeds {
        return Err(ManifestError::Seed);
    }
    Ok(InstanceSpec {
        seed,
        cpus: cpus.ok_or(ManifestError::Cpus)?,
        shared: shared.unwrap_or(false),
        pci: pci.unwrap_or([0; 4]),
    })
}

impl InstanceSpec {
    pub fn cpu_allocation(self, index: usize) -> CpuAssignment {
        CpuAssignment {
            owner: u32::try_from(index + 1).expect("instance identity overflow"),
            host_cpu_mask: self.cpus,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn one_seed_can_admit_many_residents_on_one_vm_cpu() {
        let text = "GFLUX_INSTANCES_V1\nseed=0 cpus=1 mode=shared\nseed=0 cpus=1 mode=shared\nseed=0 cpus=1 mode=shared\n";
        let mut iter = specs(text, 1).unwrap();
        for owner in 1..=3 {
            let spec = iter.next().unwrap();
            assert_eq!(spec.seed, 0);
            assert_eq!(spec.cpu_allocation(owner - 1).owner, owner as u32);
        }
        assert!(iter.next().is_none());
    }

    #[test]
    fn mixed_seed_and_sparse_cpu_maps() {
        let text = "GFLUX_INSTANCES_V1\nseed=1 cpus=2,4-5\nseed=0 cpus=1\n";
        let mut iter = specs(text, 2).unwrap();
        assert_eq!(iter.next().unwrap().cpus, 0b110100);
        assert_eq!(iter.next().unwrap().seed, 0);
    }

    #[test]
    fn device_grants_are_explicit_and_duplicate_devices_are_rejected() {
        let text = "GFLUX_INSTANCES_V1\nseed=0 cpus=1 pci=10,0x48,ff\n";
        let spec = specs(text, 1).unwrap().next().unwrap();
        assert_eq!(spec.pci, [1 << 16, 1 << 8, 0, 1 << 63]);
        assert!(specs("GFLUX_INSTANCES_V1\nseed=0 cpus=1 pci=10,10\n", 1).is_err());
    }

    #[test]
    fn invalid_manifest_cannot_partially_publish() {
        for text in [
            "GFLUX_INSTANCES_V1\n",
            "GFLUX_INSTANCES_V1\nseed=0 cpus=1\nseed=4 cpus=2\n",
            "GFLUX_INSTANCES_V1\nseed=0 cpus=1 mode=shared\nseed=0 cpus=2\n",
            "GFLUX_INSTANCES_V1\nseed=0 cpus=1 cpus=2\n",
            "GFLUX_INSTANCES_V1\nseed=0 cpus=64\n",
        ] {
            assert!(specs(text, 1).is_err(), "{text}");
        }
    }
}
