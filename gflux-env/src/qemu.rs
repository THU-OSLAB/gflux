//! Host-neutral QEMU arguments. Subprocess launch never uses a shell.
use crate::host::{Accelerator, HostBackend};
use std::collections::BTreeSet;
use std::path::PathBuf;
#[derive(Clone, Debug)]
pub struct VmConfig {
    pub name: String,
    pub image: PathBuf,
    pub cpus: usize,
    pub memory: String,
    pub accelerator: Accelerator,
    pub cpu_model: Option<String>,
    pub qemu: PathBuf,
    pub host_cpus: Option<Vec<usize>>,
    pub console_log: Option<PathBuf>,
}
impl VmConfig {
    pub fn new(host: &dyn HostBackend) -> Self {
        Self {
            name: "gflux".into(),
            image: "build/gflux-r0.iso".into(),
            cpus: 1,
            memory: "256M".into(),
            accelerator: host.capabilities().default_accelerator,
            cpu_model: None,
            qemu: host.qemu_binary().into(),
            host_cpus: None,
            console_log: None,
        }
    }
    /// Extension parsers use false to handle OCI or storage options.
    pub fn set_option(&mut self, option: &str, value: String) -> Result<bool, String> {
        match option {
            "--name" => self.name = value,
            "--image" => self.image = value.into(),
            "--cpus" => self.cpus = value.parse().map_err(|_| "invalid vCPU count")?,
            "--memory" => self.memory = value,
            "--accel" => self.accelerator = Accelerator::parse(&value)?,
            "--cpu-model" => self.cpu_model = Some(value),
            "--qemu" => self.qemu = value.into(),
            "--host-cpus" => self.host_cpus = Some(parse_cpu_list(&value)?),
            "--console-log" => self.console_log = Some(value.into()),
            _ => return Ok(false),
        }
        Ok(true)
    }
    pub fn parse(host: &dyn HostBackend, args: Vec<String>) -> Result<Self, String> {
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
    pub fn validate(&self, host: &dyn HostBackend) -> Result<(), String> {
        if self.cpus == 0 {
            return Err("vCPU count must be non-zero".into());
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
            return Err("host CPU count must match vCPU count".into());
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
        if let Some(cpu) = self.cpu_model.as_deref().or(self.accelerator.cpu_model()) {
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
        if let Some(monitor) = monitor {
            args.extend(["-S".into(), "-qmp".into(), monitor.into()]);
        }
        args
    }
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
    fn rejects_bad_sizes_and_ranges() {
        for memory in ["", "0", "256M,id=x", "256MM", "-1G"] {
            assert!(
                VmConfig::parse(
                    crate::host::current(),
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
        let mut config = VmConfig::new(crate::host::current());
        config.image = "path with spaces/guest.iso".into();
        assert_eq!(
            config.args(None, None).last().unwrap(),
            "path with spaces/guest.iso"
        );
    }
}
