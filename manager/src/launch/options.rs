//! Options accepted by the Linux host process.
use std::fs;
use std::io;
use std::path::{Path, PathBuf};

pub(super) struct Options {
    pub(super) bundle: PathBuf,
    pub(super) executable: PathBuf,
    pub(super) kernel: PathBuf,
    pub(super) init: PathBuf,
    pub(super) cpus: Vec<u32>,
    pub(super) memory: u64,
    pub(super) counter_hz: u64,
    pub(super) console_log: Option<PathBuf>,
    pub(super) console_socket: Option<PathBuf>,
    pub(super) net_ifname: Option<String>,
    pub(super) net_addr: Option<String>,
    pub(super) net_gateway: Option<String>,
}

pub(super) fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}
pub(super) fn path(path: &Path) -> io::Result<String> {
    fs::canonicalize(path)?
        .into_os_string()
        .into_string()
        .map_err(|_| invalid("host resource path is not UTF-8"))
}

/// A host interface name reaches the guest command line, which is a plain
/// string: admit only the characters a Linux interface name can contain.
fn valid_ifname(value: &str) -> bool {
    !value.is_empty()
        && value.len() < libc::IFNAMSIZ
        && value
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || b"_.:-".contains(&byte))
}

fn valid_ipv4(value: &str) -> bool {
    value.parse::<std::net::Ipv4Addr>().is_ok()
}

fn valid_ipv4_cidr(value: &str) -> bool {
    value.split_once('/').is_some_and(|(address, prefix)| {
        valid_ipv4(address) && prefix.parse::<u8>().is_ok_and(|prefix| prefix <= 32)
    })
}

impl Options {
    pub(super) fn parse(args: Vec<String>) -> io::Result<Self> {
        let mut options = std::collections::BTreeMap::new();
        let mut args = args.into_iter();
        while let Some(option) = args.next() {
            if ![
                "--bundle",
                "--host-executable",
                "--kernel",
                "--init",
                "--host-cpus",
                "--memory",
                "--counter-hz",
                "--console-log",
                "--console-socket",
                "--net-ifname",
                "--net-addr",
                "--net-gateway",
            ]
            .contains(&option.as_str())
            {
                return Err(invalid(&format!("unknown Linux option {option}")));
            }
            let value = args
                .next()
                .ok_or_else(|| invalid("missing Linux option value"))?;
            if options.insert(option, value).is_some() {
                return Err(invalid("duplicate Linux option"));
            }
        }
        let required = |name| {
            options
                .get(name)
                .cloned()
                .ok_or_else(|| invalid(&format!("{name} is required for Linux")))
        };
        let cpus = parse_cpu_list(&required("--host-cpus")?)
            .map_err(|error| invalid(&error))?
            .into_iter()
            .map(|cpu| cpu as u32)
            .collect();
        let number = |name, default| {
            options.get(name).map_or(Ok(default), |value| {
                value
                    .parse::<u64>()
                    .map_err(|_| invalid("invalid numeric Linux option"))
            })
        };
        let kernel = PathBuf::from(required("--kernel")?);
        let executable = options
            .get("--host-executable")
            .map(PathBuf::from)
            .unwrap_or_else(|| kernel.with_file_name("gflux-host-linux"));
        let net_ifname = options.get("--net-ifname").cloned();
        if net_ifname
            .as_deref()
            .is_some_and(|value| !valid_ifname(value))
        {
            return Err(invalid("invalid --net-ifname"));
        }
        let net_addr = options.get("--net-addr").cloned();
        if net_addr
            .as_deref()
            .is_some_and(|value| !valid_ipv4_cidr(value))
        {
            return Err(invalid("invalid --net-addr"));
        }
        let net_gateway = options.get("--net-gateway").cloned();
        if net_gateway
            .as_deref()
            .is_some_and(|value| !valid_ipv4(value))
        {
            return Err(invalid("invalid --net-gateway"));
        }
        Ok(Self {
            bundle: required("--bundle")?.into(),
            executable,
            kernel,
            init: required("--init")?.into(),
            cpus,
            memory: number("--memory", 512 << 20)?,
            counter_hz: number("--counter-hz", 0)?,
            console_log: options.get("--console-log").map(PathBuf::from),
            console_socket: options.get("--console-socket").map(PathBuf::from),
            net_ifname,
            net_addr,
            net_gateway,
        })
    }
}

fn parse_cpu_list(value: &str) -> Result<Vec<usize>, String> {
    let mut cpus = Vec::new();
    let mut seen = std::collections::BTreeSet::new();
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
