//! Host-neutral QEMU arguments. Subprocess launch never uses a shell.
use gflux_manager_platform::{Accelerator, Os, Platform};
use std::collections::BTreeSet;
use std::path::PathBuf;
#[derive(Clone, Debug)]
pub struct VmConfig {
    pub name: String,
    pub image: PathBuf,
    pub bios: Option<PathBuf>,
    pub cpus: usize,
    pub memory: String,
    pub accelerator: Accelerator,
    pub cpu_model: Option<String>,
    pub qemu: PathBuf,
    pub host_cpus: Option<Vec<usize>>,
    pub console_log: Option<PathBuf>,
    /// Already bound host PCI functions; repeated --vfio arguments.
    pub vfio: Vec<String>,
}
impl VmConfig {
    pub fn new(host: &dyn Platform) -> Self {
        Self {
            name: "gflux".into(),
            image: "build/gflux-uos.iso".into(),
            bios: None,
            cpus: 1,
            memory: "256M".into(),
            accelerator: host.capabilities().default_accelerator,
            cpu_model: None,
            qemu: host.qemu_binary().into(),
            host_cpus: None,
            console_log: None,
            vfio: Vec::new(),
        }
    }
    /// Extension parsers use false to handle OCI or storage options.
    pub fn set_option(&mut self, option: &str, value: String) -> Result<bool, String> {
        match option {
            "--name" => self.name = value,
            "--image" => self.image = value.into(),
            "--bios" => self.bios = Some(value.into()),
            "--cpus" => self.cpus = value.parse().map_err(|_| "invalid VM CPU count")?,
            "--memory" => self.memory = value,
            "--accel" => self.accelerator = Accelerator::parse(&value)?,
            "--cpu-model" => self.cpu_model = Some(value),
            "--qemu" => self.qemu = value.into(),
            "--host-cpus" => self.host_cpus = Some(parse_cpu_list(&value)?),
            "--console-log" => self.console_log = Some(value.into()),
            "--vfio" => self.vfio.push(parse_bdf(&value)?),
            _ => return Ok(false),
        }
        Ok(true)
    }
    pub fn parse(host: &dyn Platform, args: Vec<String>) -> Result<Self, String> {
        let mut config = Self::new(host);
        let mut iter = args.into_iter();
        while let Some(option) = iter.next() {
            let value = iter
                .next()
                .ok_or_else(|| format!("missing value for {option}"))?;
            if !config.set_option(&option, value)? {
                return Err(format!("unknown option {option:?}"));
            }
        }
        config.validate(host)?;
        Ok(config)
    }
    pub fn validate(&self, host: &dyn Platform) -> Result<(), String> {
        if !self.vfio.is_empty() {
            if host.os() != Os::Linux || self.accelerator != Accelerator::Kvm {
                return Err("VFIO requires Linux with the KVM accelerator".into());
            }
            if self.vfio.len() > 8 {
                return Err("at most eight VFIO functions are supported".into());
            }
            let mut seen = BTreeSet::new();
            for bdf in &self.vfio {
                if parse_bdf(bdf)? != *bdf || !seen.insert(bdf) {
                    return Err("VFIO functions must be unique canonical PCI BDFs".into());
                }
            }
        }
        if self.cpus == 0 {
            return Err("VM CPU count must be non-zero".into());
        }
        let digits = self.memory.trim_end_matches(['K', 'M', 'G', 'T']);
        if digits.is_empty()
            || !digits.bytes().all(|b| b.is_ascii_digit())
            || self.memory.len() - digits.len() > 1
            || !matches!(digits.parse::<u64>(), Ok(1..))
        {
            return Err("memory must be a positive integer with optional K/M/G/T suffix".into());
        }
        if self.name.is_empty()
            || !self
                .name
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b"-_".contains(&b))
        {
            return Err("guest name may contain only ASCII letters, digits, '-' and '_'".into());
        }
        if !host.capabilities().accelerators.contains(&self.accelerator) {
            return Err(format!(
                "{} accelerator is not supported by {:?}",
                self.accelerator.name(),
                host.os()
            ));
        }
        if self
            .host_cpus
            .as_ref()
            .is_some_and(|cpus| cpus.len() != self.cpus)
        {
            return Err("host CPU count must match VM CPU count".into());
        }
        if self.host_cpus.is_some() && !host.capabilities().exact_cpu_affinity {
            return Err(format!(
                "{:?} does not support exact CPU binding",
                host.os()
            ));
        }
        if self
            .console_log
            .as_ref()
            .is_some_and(|p| p.to_string_lossy().contains([',', '\0']))
        {
            return Err("invalid console-log path".into());
        }
        Ok(())
    }
    pub fn args(&self, console: Option<&str>, monitor: Option<&str>) -> Vec<String> {
        let mut args = vec![
            "-name".into(),
            format!("{},debug-threads=on", self.name),
            "-machine".into(),
            format!("q35,accel={}", self.accelerator.name()),
        ];
        if let Some(cpu) = self
            .cpu_model
            .as_deref()
            .or_else(|| cpu_model(self.accelerator))
        {
            args.extend(["-cpu".into(), cpu.into()]);
        }
        args.extend([
            "-smp".into(),
            self.cpus.to_string(),
            "-m".into(),
            self.memory.clone(),
            "-display".into(),
            "none".into(),
            "-serial".into(),
            "chardev:gflux-stdio".into(),
            "-chardev".into(),
            console.unwrap_or("stdio,id=gflux-stdio,signal=off").into(),
            "-monitor".into(),
            "none".into(),
            "-no-reboot".into(),
            "-no-shutdown".into(),
            "-cdrom".into(),
            self.image.display().to_string(),
        ]);
        if let Some(bios) = &self.bios {
            args.extend(["-bios".into(), bios.display().to_string()]);
        }
        if !self.vfio.is_empty() {
            // host currently protects MSI-X through its low MMIO register gates.
            // Place VF BARs below 4 GiB on the firmware-assigned root bus.
            args.extend([
                "-fw_cfg".into(),
                "name=opt/org.seabios/pci64,string=off".into(),
            ]);
            for (index, bdf) in self.vfio.iter().enumerate() {
                args.extend([
                    "-device".into(),
                    format!(
                        "vfio-pci,host={bdf},id=gflux-vfio{index},bus=pcie.0,addr=0x{:x},rombar=0",
                        0x10 + index
                    ),
                ]);
            }
        }
        if let Some(monitor) = monitor {
            args.extend(["-S".into(), "-qmp".into(), monitor.into()]);
        }
        args
    }
}
/// QEMU CPU model implied by an accelerator when the caller names none.
fn cpu_model(accelerator: Accelerator) -> Option<&'static str> {
    match accelerator {
        Accelerator::Kvm => Some("host"),
        Accelerator::Tcg => Some("max"),
        Accelerator::Whpx => None,
    }
}

/// Parse before building QEMU's comma-delimited device property string.
fn parse_bdf(value: &str) -> Result<String, String> {
    let bytes = value.as_bytes();
    if bytes.len() != 12
        || bytes[4] != b':'
        || bytes[7] != b':'
        || bytes[10] != b'.'
        || !bytes
            .iter()
            .enumerate()
            .all(|(i, b)| matches!(i, 4 | 7 | 10) || b.is_ascii_hexdigit())
    {
        return Err("VFIO BDF must have form dddd:bb:ss.f".into());
    }
    let slot = u8::from_str_radix(&value[8..10], 16).map_err(|_| "invalid PCI slot")?;
    let function = u8::from_str_radix(&value[11..], 16).map_err(|_| "invalid PCI function")?;
    if slot > 31 || function > 7 {
        return Err("PCI slot/function out of range".into());
    }
    Ok(value.to_ascii_lowercase())
}

pub fn parse_cpu_list(value: &str) -> Result<Vec<usize>, String> {
    let mut cpus = Vec::new();
    let mut seen = BTreeSet::new();
    for part in value.split(',') {
        let (start, end) = if let Some((a, b)) = part.split_once('-') {
            (
                a.parse::<usize>().map_err(|_| "invalid CPU range")?,
                b.parse::<usize>().map_err(|_| "invalid CPU range")?,
            )
        } else {
            let n = part.parse::<usize>().map_err(|_| "invalid CPU number")?;
            (n, n)
        };
        if start > end || end >= 1024 {
            return Err("CPU range must be ascending and within 0..1024".into());
        }
        for cpu in start..=end {
            if !seen.insert(cpu) {
                return Err(format!("host CPU {cpu} appears more than once"));
            }
            cpus.push(cpu);
        }
    }
    if cpus.is_empty() {
        return Err("host CPU list must not be empty".into());
    }
    Ok(cpus)
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn vfio_arguments_are_bounded_and_cannot_inject_qemu_properties() {
        assert_eq!(parse_bdf("000A:6F:1F.7").unwrap(), "000a:6f:1f.7");
        for bdf in [
            "69:00.2",
            "0000:69:20.0",
            "0000:69:00.8",
            "0000:69:00.0,rombar=1",
        ] {
            assert!(parse_bdf(bdf).is_err());
        }
        let mut config = VmConfig::new(gflux_manager_platform::current());
        config.vfio = vec!["0000:69:00.2".into()];
        let args = config.args(None, None);
        assert!(args.iter().any(
            |a| a == "vfio-pci,host=0000:69:00.2,id=gflux-vfio0,bus=pcie.0,addr=0x10,rombar=0"
        ));
        config.vfio.push(config.vfio[0].clone());
        assert!(config.validate(gflux_manager_platform::current()).is_err());
        config.vfio.pop();
        config.accelerator = Accelerator::Tcg;
        assert!(config.validate(gflux_manager_platform::current()).is_err());
    }

    #[test]
    fn rejects_bad_sizes_and_ranges() {
        for memory in ["", "0", "256M,id=x", "256MM", "-1G"] {
            assert!(
                VmConfig::parse(
                    gflux_manager_platform::current(),
                    vec!["--memory".into(), memory.into()]
                )
                .is_err()
            );
        }
        assert_eq!(parse_cpu_list("4-6,9,2").unwrap(), vec![4, 5, 6, 9, 2]);
        for list in ["", "4-6,6", "7-3", "0-18446744073709551615"] {
            assert!(parse_cpu_list(list).is_err());
        }
    }
    #[test]
    fn preserves_paths_in_argv() {
        let mut config = VmConfig::new(gflux_manager_platform::current());
        config.image = "path with spaces/guest.iso".into();
        assert_eq!(
            config.args(None, None).last().unwrap(),
            "path with spaces/guest.iso"
        );
    }
}
