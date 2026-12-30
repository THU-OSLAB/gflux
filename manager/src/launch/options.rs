//! Launch options shared by `gflux-manager run-bundle`, `gflux-runtime`, and CLI usage.
use std::env;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::process::Command;

/// Specification of one launch flag, its optional `gflux-runtime` environment
/// variable, and its CLI synopsis placeholder.
pub(crate) struct OptionSpec {
    pub(crate) flag: &'static str,
    pub(crate) env: Option<&'static str>,
    pub(crate) value_name: Option<&'static str>,
    pub(crate) required: bool,
}

/// Single source of truth for launch flags and `GFLUX_*` environment variables.
pub(crate) const OPTION_SPECS: &[OptionSpec] = &[
    OptionSpec {
        flag: "--bundle",
        env: None,
        value_name: Some("DIRECTORY"),
        required: true,
    },
    OptionSpec {
        flag: "--kernel",
        env: Some("GFLUX_KERNEL"),
        value_name: Some("GUEST_ELF"),
        required: true,
    },
    OptionSpec {
        flag: "--init",
        env: Some("GFLUX_INIT"),
        value_name: Some("INIT"),
        required: true,
    },
    OptionSpec {
        flag: "--host-cpus",
        env: Some("GFLUX_HOST_CPUS"),
        value_name: Some("LIST"),
        required: true,
    },
    OptionSpec {
        flag: "--counter-hz",
        env: Some("GFLUX_COUNTER_HZ"),
        value_name: Some("HZ"),
        required: false,
    },
    OptionSpec {
        flag: "--memory",
        env: Some("GFLUX_MEMORY_BYTES"),
        value_name: Some("BYTES"),
        required: false,
    },
    OptionSpec {
        flag: "--host-executable",
        env: Some("GFLUX_HOST_EXECUTABLE"),
        value_name: Some("EXECUTABLE"),
        required: false,
    },
    OptionSpec {
        flag: "--console-log",
        env: None,
        value_name: Some("NEW_PATH"),
        required: false,
    },
    OptionSpec {
        flag: "--console-socket",
        env: None,
        value_name: None,
        required: false,
    },
    OptionSpec {
        flag: "--net-ifname",
        env: Some("GFLUX_NET_IFNAME"),
        value_name: Some("IFNAME"),
        required: false,
    },
    OptionSpec {
        flag: "--net-addr",
        env: Some("GFLUX_NET_ADDR"),
        value_name: Some("ADDR/PREFIX"),
        required: false,
    },
    OptionSpec {
        flag: "--net-gateway",
        env: Some("GFLUX_NET_GATEWAY"),
        value_name: Some("ADDR"),
        required: false,
    },
];

/// Forward all configured `GFLUX_*` launch environment variables to `command`
/// as CLI options, failing if any required variable is absent.
pub(crate) fn append_env_args(command: &mut Command) -> io::Result<()> {
    for spec in OPTION_SPECS {
        let Some(key) = spec.env else { continue };
        match env::var_os(key) {
            Some(value) => {
                command.arg(spec.flag).arg(value);
            }
            None if spec.required => return Err(io::Error::other(format!("missing {key}"))),
            None => {}
        }
    }
    Ok(())
}

/// Format the `run-bundle` option synopsis from [`OPTION_SPECS`].
pub(crate) fn run_bundle_usage() -> String {
    let mut parts = Vec::new();
    for spec in OPTION_SPECS {
        let Some(name) = spec.value_name else {
            continue;
        };
        if spec.required {
            parts.push(format!("{} {name}", spec.flag));
        } else {
            parts.push(format!("[{} {name}]", spec.flag));
        }
    }
    parts.join(" ")
}

/// Parsed options for one host process launch.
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

pub(super) fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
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
    /// Parse `run-bundle` / `__supervise` CLI arguments against [`OPTION_SPECS`].
    pub(super) fn parse(args: Vec<String>) -> io::Result<Self> {
        let mut options = std::collections::BTreeMap::new();
        let mut args = args.into_iter();
        while let Some(option) = args.next() {
            if !OPTION_SPECS.iter().any(|spec| spec.flag == option) {
                return Err(invalid(format!("unknown launch option {option}")));
            }
            let value = args
                .next()
                .ok_or_else(|| invalid(format!("missing value for option {option}")))?;
            if options.insert(option.clone(), value).is_some() {
                return Err(invalid(format!("duplicate option {option}")));
            }
        }
        let required = |name| {
            options
                .get(name)
                .cloned()
                .ok_or_else(|| invalid(format!("{name} is required")))
        };
        let cpus = parse_cpu_list(&required("--host-cpus")?)
            .map_err(invalid)?
            .into_iter()
            .map(|cpu| cpu as u32)
            .collect();
        let number = |name, default| {
            options.get(name).map_or(Ok(default), |value| {
                value
                    .parse::<u64>()
                    .map_err(|_| invalid(format!("invalid numeric value for {name}: {value:?}")))
            })
        };
        let kernel = PathBuf::from(required("--kernel")?);
        let executable = options
            .get("--host-executable")
            .map(PathBuf::from)
            .unwrap_or_else(|| kernel.with_file_name("gflux-host-linux"));
        let net_ifname = options.get("--net-ifname").cloned();
        if let Some(value) = net_ifname.as_deref()
            && !valid_ifname(value)
        {
            return Err(invalid(format!("invalid --net-ifname {value:?}")));
        }
        let net_addr = options.get("--net-addr").cloned();
        if let Some(value) = net_addr.as_deref()
            && !valid_ipv4_cidr(value)
        {
            return Err(invalid(format!("invalid --net-addr {value:?}")));
        }
        let net_gateway = options.get("--net-gateway").cloned();
        if let Some(value) = net_gateway.as_deref()
            && !valid_ipv4(value)
        {
            return Err(invalid(format!("invalid --net-gateway {value:?}")));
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
                a.parse::<usize>()
                    .map_err(|_| format!("invalid CPU range {part:?}"))?,
                b.parse::<usize>()
                    .map_err(|_| format!("invalid CPU range {part:?}"))?,
            )
        } else {
            let n = part
                .parse::<usize>()
                .map_err(|_| format!("invalid CPU number {part:?}"))?;
            (n, n)
        };
        if start > end || end >= 1024 {
            return Err(format!(
                "CPU range {part:?} must be ascending and within 0..1024"
            ));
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
