//! OCI preparation and authority admission. The LibOS init consumes
//! a bounded, versioned launch description and uses normal Linux syscalls.
use crate::hostfs::{Cache, Export, Manifest, authorized_source};
use gflux_abi::launch::{self, Launch, Mount as LaunchMount};
use serde::Deserialize;
use std::collections::BTreeMap;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Read, Write};
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
use std::path::{Component, Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

const CONFIG_LIMIT: u64 = 1024 * 1024;
const MAX_STRINGS: usize = 1024;
const MAX_MOUNTS: usize = 64;
const FLAG_ROOT_RO: u32 = 1;
const FLAG_TERMINAL: u32 = 2;
const FLAG_NO_NEW_PRIVS: u32 = 4;
const FLAG_IMMUTABLE_EXEC: u32 = 8;
const EXEC_IMAGE_ANNOTATION: &str = "org.gflux.exec-image";
const ROOT_CACHE_ANNOTATION: &str = "org.gflux.hostfs.root-cache";
const BIND_CACHE_ANNOTATION: &str = "org.gflux.hostfs.bind-cache";

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Config {
    oci_version: String,
    root: Root,
    process: Process,
    #[serde(default)]
    mounts: Vec<Mount>,
    #[serde(default)]
    hostname: String,
    #[serde(default)]
    annotations: BTreeMap<String, String>,
    #[serde(default)]
    linux: Linux,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Root {
    path: PathBuf,
    #[serde(default)]
    readonly: bool,
}

fn immutable_exec(annotations: &BTreeMap<String, String>, readonly: bool) -> io::Result<bool> {
    match annotations.get(EXEC_IMAGE_ANNOTATION).map(String::as_str) {
        None => Ok(false),
        Some("immutable-root") if readonly => Ok(true),
        Some("immutable-root") => Err(invalid("immutable execution images require root.readonly")),
        Some(_) => Err(invalid("unsupported org.gflux.exec-image policy")),
    }
}

fn root_cache(
    annotations: &BTreeMap<String, String>,
    readonly: bool,
    image: bool,
) -> io::Result<Cache> {
    let policy = match annotations.get(ROOT_CACHE_ANNOTATION) {
        Some(value) => serde_json::from_value(serde_json::Value::String(value.clone()))
            .map_err(|error| invalid(format!("invalid root cache policy: {error}")))?,
        None if image => Cache::Immutable,
        None => Cache::Exclusive,
    };
    if policy == Cache::Immutable && !readonly {
        return Err(invalid("immutable root caching requires root.readonly"));
    }
    if image && policy != Cache::Immutable {
        return Err(invalid("execution images require immutable root caching"));
    }
    Ok(policy)
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Process {
    args: Vec<String>,
    #[serde(default)]
    env: Vec<String>,
    cwd: String,
    user: User,
    #[serde(default)]
    terminal: bool,
    #[serde(default)]
    no_new_privileges: bool,
    oom_score_adj: Option<i32>,
    console_size: Option<ConsoleSize>,
    #[serde(default)]
    rlimits: Vec<ResourceLimit>,
    capabilities: Option<Capabilities>,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields)]
struct Capabilities {
    bounding: Option<Vec<String>>,
    permitted: Option<Vec<String>>,
    effective: Option<Vec<String>>,
    inheritable: Option<Vec<String>>,
    ambient: Option<Vec<String>>,
}

// Linux uapi capability bit order (CAP_CHOWN=0 through CAP_CHECKPOINT_RESTORE=40).
const CAPABILITY_NAMES: &[&str] = &[
    "CAP_CHOWN",
    "CAP_DAC_OVERRIDE",
    "CAP_DAC_READ_SEARCH",
    "CAP_FOWNER",
    "CAP_FSETID",
    "CAP_KILL",
    "CAP_SETGID",
    "CAP_SETUID",
    "CAP_SETPCAP",
    "CAP_LINUX_IMMUTABLE",
    "CAP_NET_BIND_SERVICE",
    "CAP_NET_BROADCAST",
    "CAP_NET_ADMIN",
    "CAP_NET_RAW",
    "CAP_IPC_LOCK",
    "CAP_IPC_OWNER",
    "CAP_SYS_MODULE",
    "CAP_SYS_RAWIO",
    "CAP_SYS_CHROOT",
    "CAP_SYS_PTRACE",
    "CAP_SYS_PACCT",
    "CAP_SYS_ADMIN",
    "CAP_SYS_BOOT",
    "CAP_SYS_NICE",
    "CAP_SYS_RESOURCE",
    "CAP_SYS_TIME",
    "CAP_SYS_TTY_CONFIG",
    "CAP_MKNOD",
    "CAP_LEASE",
    "CAP_AUDIT_WRITE",
    "CAP_AUDIT_CONTROL",
    "CAP_SETFCAP",
    "CAP_MAC_OVERRIDE",
    "CAP_MAC_ADMIN",
    "CAP_SYSLOG",
    "CAP_WAKE_ALARM",
    "CAP_BLOCK_SUSPEND",
    "CAP_AUDIT_READ",
    "CAP_PERFMON",
    "CAP_BPF",
    "CAP_CHECKPOINT_RESTORE",
];
const CAP_BOUNDING: usize = 0;
const CAP_PERMITTED: usize = 1;
const CAP_EFFECTIVE: usize = 2;
const CAP_INHERITABLE: usize = 3;
const CAP_AMBIENT: usize = 4;
const CAP_SET_COUNT: usize = 5;

fn normalize_capabilities(
    policy: Option<&Capabilities>,
) -> io::Result<(u32, [u64; CAP_SET_COUNT])> {
    let Some(policy) = policy else {
        return Ok((0, [0; CAP_SET_COUNT]));
    };
    let mut present = 0;
    let mut masks = [0; CAP_SET_COUNT];
    for (set, names) in [
        (CAP_BOUNDING, &policy.bounding),
        (CAP_PERMITTED, &policy.permitted),
        (CAP_EFFECTIVE, &policy.effective),
        (CAP_INHERITABLE, &policy.inheritable),
        (CAP_AMBIENT, &policy.ambient),
    ] {
        if let Some(names) = names {
            present |= 1 << set;
            for name in names {
                let bit = CAPABILITY_NAMES
                    .iter()
                    .position(|known| known == name)
                    .ok_or_else(|| {
                        invalid(format!(
                            "unknown capability {name}; refusing an unapplied policy"
                        ))
                    })?;
                masks[set] |= 1u64 << bit;
            }
        }
    }
    if present & (1 << CAP_PERMITTED | 1 << CAP_EFFECTIVE)
        == (1 << CAP_PERMITTED | 1 << CAP_EFFECTIVE)
        && masks[CAP_EFFECTIVE] & !masks[CAP_PERMITTED] != 0
    {
        return Err(invalid(
            "effective capabilities must be a subset of permitted",
        ));
    }
    for required in [CAP_PERMITTED, CAP_INHERITABLE] {
        if present & (1 << CAP_AMBIENT | 1 << required) == (1 << CAP_AMBIENT | 1 << required)
            && masks[CAP_AMBIENT] & !masks[required] != 0
        {
            return Err(invalid(
                "ambient capabilities must be permitted and inheritable",
            ));
        }
    }
    Ok((present, masks))
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ResourceLimit {
    #[serde(rename = "type")]
    kind: String,
    soft: u64,
    hard: u64,
}

const RESOURCE_LIMITS: &[(&str, u32)] = &[
    ("RLIMIT_CPU", libc::RLIMIT_CPU),
    ("RLIMIT_FSIZE", libc::RLIMIT_FSIZE),
    ("RLIMIT_DATA", libc::RLIMIT_DATA),
    ("RLIMIT_STACK", libc::RLIMIT_STACK),
    ("RLIMIT_CORE", libc::RLIMIT_CORE),
    ("RLIMIT_RSS", libc::RLIMIT_RSS),
    ("RLIMIT_NPROC", libc::RLIMIT_NPROC),
    ("RLIMIT_NOFILE", libc::RLIMIT_NOFILE),
    ("RLIMIT_MEMLOCK", libc::RLIMIT_MEMLOCK),
    ("RLIMIT_AS", libc::RLIMIT_AS),
    ("RLIMIT_LOCKS", libc::RLIMIT_LOCKS),
    ("RLIMIT_SIGPENDING", libc::RLIMIT_SIGPENDING),
    ("RLIMIT_MSGQUEUE", libc::RLIMIT_MSGQUEUE),
    ("RLIMIT_NICE", libc::RLIMIT_NICE),
    ("RLIMIT_RTPRIO", libc::RLIMIT_RTPRIO),
    ("RLIMIT_RTTIME", libc::RLIMIT_RTTIME),
];

fn normalize_rlimits(limits: &[ResourceLimit]) -> io::Result<Vec<(u32, u64, u64)>> {
    let mut seen = std::collections::BTreeSet::new();
    let mut result = Vec::new();
    if limits.len() > RESOURCE_LIMITS.len() {
        return Err(invalid("too many process resource limits"));
    }
    for limit in limits {
        let resource = RESOURCE_LIMITS
            .iter()
            .find(|(name, _)| *name == limit.kind)
            .map(|(_, value)| *value)
            .ok_or_else(|| invalid(format!("unknown rlimit {}", limit.kind)))?;
        if !seen.insert(resource) {
            return Err(invalid(format!("duplicate rlimit {}", limit.kind)));
        }
        if limit.soft > limit.hard {
            return Err(invalid(format!(
                "{} soft limit exceeds hard limit",
                limit.kind
            )));
        }
        result.push((resource, limit.soft, limit.hard));
    }
    Ok(result)
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct User {
    uid: u32,
    gid: u32,
    #[serde(default)]
    additional_gids: Vec<u32>,
    umask: Option<u32>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ConsoleSize {
    width: u16,
    height: u16,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Mount {
    destination: String,
    source: Option<String>,
    #[serde(rename = "type", default)]
    kind: String,
    #[serde(default)]
    options: Vec<String>,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Linux {
    seccomp: Option<crate::seccomp::Policy>,
    cgroups_path: Option<PathBuf>,
    #[serde(default)]
    resources: Resources,
    #[serde(default)]
    sysctl: BTreeMap<String, String>,
    #[serde(default)]
    namespaces: Vec<Namespace>,
    #[serde(default)]
    masked_paths: Vec<String>,
    #[serde(default)]
    readonly_paths: Vec<String>,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Resources {
    #[serde(default)]
    devices: Vec<DevicePolicy>,
    #[serde(rename = "blockIO")]
    _block_io: Option<EmptyResource>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct EmptyResource {}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct DevicePolicy {
    allow: bool,
    #[serde(rename = "type")]
    kind: Option<String>,
    major: Option<i64>,
    minor: Option<i64>,
    access: Option<String>,
}

impl DevicePolicy {
    fn normalize(self) -> io::Result<launch::DeviceRule> {
        fn number(input: Option<i64>) -> io::Result<Option<u32>> {
            match input {
                None | Some(-1) => Ok(None),
                Some(n) if (0..i64::from(u32::MAX)).contains(&n) => Ok(Some(n as u32)),
                _ => Err(invalid("invalid OCI device number")),
            }
        }
        let kind = match self.kind.as_deref().unwrap_or("a") {
            "a" => 0,
            "b" => 1,
            "c" => 2,
            _ => return Err(invalid("unknown OCI device type")),
        };
        let mut access = 0;
        for c in self.access.as_deref().unwrap_or("rwm").bytes() {
            access |= match c {
                b'm' => 1,
                b'r' => 2,
                b'w' => 4,
                _ => return Err(invalid("invalid OCI device access")),
            };
        }
        if access == 0 {
            return Err(invalid("empty OCI device access"));
        }
        Ok(launch::DeviceRule {
            allow: self.allow,
            kind,
            major: number(self.major)?,
            minor: number(self.minor)?,
            access,
        })
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Namespace {
    #[serde(rename = "type")]
    kind: String,
    path: Option<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct BindCache {
    destination: String,
    cache: Cache,
}

fn bind_cache_policies(
    annotations: &BTreeMap<String, String>,
    mounts: &[Mount],
) -> io::Result<BTreeMap<String, Cache>> {
    let mut policies = BTreeMap::new();
    let Some(json) = annotations.get(BIND_CACHE_ANNOTATION) else {
        return Ok(policies);
    };
    let entries: Vec<BindCache> = serde_json::from_str(json)
        .map_err(|error| invalid(format!("{BIND_CACHE_ANNOTATION}: {error}")))?;
    if entries.len() > MAX_MOUNTS {
        return Err(invalid("too many bind cache policies"));
    }
    for entry in entries {
        container_path(&entry.destination)?;
        let mut targets = mounts
            .iter()
            .filter(|m| Path::new(&m.destination) == Path::new(&entry.destination));
        let target = targets
            .next()
            .filter(|m| m.options.iter().any(|o| o == "bind" || o == "rbind"));
        let Some(target) = target else {
            return Err(invalid("cache policy must name an OCI bind destination"));
        };
        if targets.next().is_some()
            || policies
                .insert(target.destination.clone(), entry.cache)
                .is_some()
        {
            return Err(invalid(
                "cache policy must name one unique OCI bind destination",
            ));
        }
    }
    Ok(policies)
}

pub struct Prepared {
    pub cgroup_path: Option<PathBuf>,
    pub manifest: Manifest,
    pub directory: PathBuf,
    pub terminal: bool,
    pub(crate) console_size: (u16, u16),
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

fn valid_string(value: &str) -> io::Result<()> {
    if value.len() > 4095 || value.as_bytes().contains(&0) {
        return Err(invalid("OCI string exceeds 4095 bytes or contains NUL"));
    }
    Ok(())
}

fn container_path(value: &str) -> io::Result<()> {
    valid_string(value)?;
    if !value.starts_with('/')
        || Path::new(value)
            .components()
            .any(|part| matches!(part, Component::ParentDir))
    {
        return Err(invalid(format!(
            "container path must be absolute without '..': {value:?}"
        )));
    }
    Ok(())
}

fn validate_policy_paths(paths: &[String]) -> io::Result<()> {
    if paths.len() > MAX_STRINGS {
        return Err(invalid("too many OCI path policies"));
    }
    for path in paths {
        container_path(path)?;
    }
    Ok(())
}

fn normalize_mount(
    mount: Mount,
    base: &Path,
    exports: &mut Vec<Export>,
    cache: Cache,
    monitor: bool,
) -> io::Result<LaunchMount> {
    container_path(&mount.destination)?;
    if mount.destination == "/" {
        return Err(invalid("mounts must not replace the OCI root"));
    }
    let mut flags = 0;
    let mut data = Vec::new();
    let mut bind = mount.kind == "bind";
    let mut recursive = false;
    for option in mount.options {
        valid_string(&option)?;
        match option.as_str() {
            "bind" => bind = true,
            "rbind" => {
                bind = true;
                recursive = true;
            }
            "ro" => flags |= libc::MS_RDONLY,
            "rw" => flags &= !libc::MS_RDONLY,
            "nodev" => flags |= libc::MS_NODEV,
            "dev" => flags &= !libc::MS_NODEV,
            "nosuid" => flags |= libc::MS_NOSUID,
            "suid" => flags &= !libc::MS_NOSUID,
            "noexec" => flags |= libc::MS_NOEXEC,
            "exec" => flags &= !libc::MS_NOEXEC,
            "noatime" => flags |= libc::MS_NOATIME,
            "atime" => flags &= !libc::MS_NOATIME,
            "nodiratime" => flags |= libc::MS_NODIRATIME,
            "diratime" => flags &= !libc::MS_NODIRATIME,
            "relatime" => flags |= libc::MS_RELATIME,
            "norelatime" => flags &= !libc::MS_RELATIME,
            "strictatime" => flags |= libc::MS_STRICTATIME,
            "nostrictatime" => flags &= !libc::MS_STRICTATIME,
            "dirsync" => flags |= libc::MS_DIRSYNC,
            "lazytime" => flags |= libc::MS_LAZYTIME,
            "nolazytime" => flags &= !libc::MS_LAZYTIME,
            "sync" => flags |= libc::MS_SYNCHRONOUS,
            "async" => flags &= !libc::MS_SYNCHRONOUS,
            "defaults" => (),
            "private" | "rprivate" => (), // whole guest mount namespace is private
            "shared" | "rshared" | "slave" | "rslave" | "unbindable" | "runbindable"
            | "remount" | "idmap" | "ridmap" => {
                return Err(invalid(format!("unsupported mount option {option}")));
            }
            _ if option.contains(',') => return Err(invalid("comma inside one mount option")),
            _ => data.push(option),
        }
    }
    let (source, kind) = if bind {
        if cache == Cache::Immutable && flags & libc::MS_RDONLY == 0 {
            return Err(invalid("immutable bind exports require ro"));
        }
        let requested = base.join(
            mount
                .source
                .ok_or_else(|| invalid("bind mount requires source"))?,
        );
        let canonical = fs::canonicalize(requested)?;
        let file = !monitor && canonical.is_file();
        if recursive && !file {
            return Err(invalid("recursive directory exports are unsupported"));
        }
        let source = if file {
            canonical
        } else {
            authorized_source(&canonical)?
        };
        let tag = format!("gflux-bind-{}", exports.len());
        exports.push(Export {
            tag: tag.clone(),
            source,
            read_only: flags & libc::MS_RDONLY != 0,
            cache,
            epoch: 1,
        });
        flags |= libc::MS_NODEV | libc::MS_NOSUID;
        (
            tag,
            if file {
                launch::FILE_EXPORT
            } else {
                launch::EXPORT_FILESYSTEM
            }
            .into(),
        )
    } else {
        let kind = if !monitor && mount.kind == "cgroup" {
            "cgroup2".to_owned()
        } else {
            mount.kind
        };
        match kind.as_str() {
            "proc" | "sysfs" | "tmpfs" | "devpts" | "mqueue" | "cgroup2" => (),
            _ => {
                return Err(invalid(format!("unsupported guest filesystem {:?}", kind)));
            }
        }
        (mount.source.unwrap_or_else(|| kind.clone()), kind)
    };
    Ok(LaunchMount {
        target: mount.destination,
        source,
        kind,
        data: data.join(","),
        flags,
    })
}

pub fn prepare(bundle: &Path, backend_cpu: Option<usize>) -> io::Result<Prepared> {
    prepare_resources(bundle, backend_cpu, true, None)
}

pub fn prepare_linux(bundle: &Path) -> io::Result<Prepared> {
    prepare_resources(bundle, None, false, None)
}

pub(crate) fn prepare_linux_created(bundle: &Path, directory: &Path) -> io::Result<Prepared> {
    prepare_resources(bundle, None, false, Some(directory))
}

fn prepare_resources(
    bundle: &Path,
    backend_cpu: Option<usize>,
    monitor: bool,
    control: Option<&Path>,
) -> io::Result<Prepared> {
    let base = fs::canonicalize(bundle)?;
    let mut json = Vec::new();
    File::open(base.join("config.json"))?
        .take(CONFIG_LIMIT + 1)
        .read_to_end(&mut json)?;
    if json.len() as u64 > CONFIG_LIMIT {
        return Err(invalid("OCI config exceeds 1 MiB"));
    }
    let config: Config =
        serde_json::from_slice(&json).map_err(|error| invalid(format!("OCI JSON: {error}")))?;
    if monitor && config.linux.cgroups_path.is_some() {
        return Err(invalid("cgroupsPath is available on the Linux backend"));
    }
    let version: Vec<_> = config.oci_version.split('.').collect();
    if version.len() != 3
        || version[0] != "1"
        || version[1].parse::<u32>().is_err()
        || version[2].parse::<u32>().is_err()
    {
        return Err(invalid("expected an OCI 1.x.y version"));
    }
    let mut process = config.process;
    let rlimits = normalize_rlimits(&process.rlimits)?;
    let (cap_present, cap_masks) = normalize_capabilities(process.capabilities.as_ref())?;
    if process.args.is_empty()
        || process.args[0].is_empty()
        || process.args.len() > MAX_STRINGS
        || process.env.len() > MAX_STRINGS
        || process.user.additional_gids.len() > MAX_STRINGS
        || config.mounts.len() > MAX_MOUNTS
    {
        return Err(invalid(
            "OCI argument/environment/group/mount limits exceeded",
        ));
    }
    container_path(&process.cwd)?;
    for value in process.args.iter().chain(&process.env) {
        valid_string(value)?;
    }
    for value in &process.env {
        if !value
            .split_once('=')
            .is_some_and(|(name, _)| !name.is_empty())
        {
            return Err(invalid("OCI environment entries must be NAME=value"));
        }
    }
    // Match Flux's configured runtime fallback only when OCI did not supply
    // LD_LIBRARY_PATH. The image's Flux DSOs replace these files by guest bind
    // mounts; no bundle file is overwritten and no host environment leaks in.
    if !process
        .env
        .iter()
        .any(|value| value.starts_with("LD_LIBRARY_PATH="))
    {
        if process.env.len() == MAX_STRINGS {
            return Err(invalid("no room for runtime library path"));
        }
        #[cfg(target_arch="x86_64")]
        process.env.push("LD_LIBRARY_PATH=/lib/x86_64-linux-gnu:/usr/lib/x86_64-linux-gnu:/lib64:/usr/lib64:/lib:/usr/lib".into());
    }
    let mut namespaces: u32 = libc::CLONE_NEWNS as u32;
    let mut seen = std::collections::BTreeSet::new();
    for namespace in config.linux.namespaces {
        if namespace.path.is_some() || !seen.insert(namespace.kind.clone()) {
            return Err(invalid(
                "namespace joining and duplicate namespace entries are unsupported",
            ));
        }
        namespaces |= match namespace.kind.as_str() {
            "mount" => libc::CLONE_NEWNS,
            "pid" => libc::CLONE_NEWPID,
            "uts" => libc::CLONE_NEWUTS,
            "ipc" => libc::CLONE_NEWIPC,
            "network" => libc::CLONE_NEWNET,
            "cgroup" => libc::CLONE_NEWCGROUP,
            "time" => libc::CLONE_NEWTIME,
            _ => return Err(invalid(format!("unsupported namespace {}", namespace.kind))),
        } as u32;
    }
    let mut port_start = None;
    let mut ping_group_range = None;
    for (key, value) in config.linux.sysctl {
        if namespaces & libc::CLONE_NEWNET as u32 == 0 {
            return Err(invalid(format!(
                "sysctl {key} requires a private network namespace"
            )));
        }
        match key.as_str() {
            "net.ipv4.ip_unprivileged_port_start" => {
                port_start = Some(
                    value
                        .trim()
                        .parse::<u16>()
                        .map_err(|_| invalid(format!("invalid {key}")))?,
                );
            }
            "net.ipv4.ping_group_range" => {
                let mut parts = value.split_ascii_whitespace();
                let mut gid = || {
                    parts
                        .next()
                        .and_then(|p| p.parse::<u32>().ok())
                        .ok_or_else(|| invalid(format!("invalid {key}")))
                };
                ping_group_range = Some((gid()?, gid()?));
                if parts.next().is_some() {
                    return Err(invalid(format!("invalid {key}")));
                }
            }
            _ => return Err(invalid(format!("unsupported sysctl {key}"))),
        }
    }
    validate_policy_paths(&config.linux.masked_paths)?;
    validate_policy_paths(&config.linux.readonly_paths)?;
    if !config.hostname.is_empty() && namespaces & libc::CLONE_NEWUTS as u32 == 0 {
        return Err(invalid("hostname requires a UTS namespace"));
    }
    if process.console_size.is_some() && !process.terminal {
        return Err(invalid("consoleSize requires terminal=true"));
    }
    let umask = process.user.umask.unwrap_or(0o022);
    if umask > 0o777 {
        return Err(invalid("invalid process user umask"));
    }
    let image_root = immutable_exec(&config.annotations, config.root.readonly)?;
    let cache = root_cache(&config.annotations, config.root.readonly, image_root)?;
    let root = authorized_source(&base.join(config.root.path))?;
    let mut exports = vec![Export {
        tag: "gflux-root".into(),
        source: root,
        read_only: config.root.readonly,
        cache,
        epoch: 1,
    }];
    let mut caches = bind_cache_policies(&config.annotations, &config.mounts)?;
    let mut mounts = Vec::new();
    for mount in config.mounts {
        let cache = caches.remove(&mount.destination).unwrap_or(if monitor {
            Cache::Mutable
        } else {
            Cache::Exclusive
        });
        mounts.push(normalize_mount(mount, &base, &mut exports, cache, monitor)?);
    }
    crate::hostfs::validate_cache_aliases(&exports)?;
    if monitor
        && exports.len() + 1 + usize::from(!process.terminal) > gflux_abi::limits::MAX_PCI_DEVICES
    {
        return Err(invalid("too many OCI host exports"));
    }
    let flags = if config.root.readonly {
        FLAG_ROOT_RO
    } else {
        0
    } | if image_root { FLAG_IMMUTABLE_EXEC } else { 0 }
        | if process.terminal { FLAG_TERMINAL } else { 0 }
        | if process.no_new_privileges {
            FLAG_NO_NEW_PRIVS
        } else {
            0
        };
    let size = process.console_size.unwrap_or(ConsoleSize {
        width: 80,
        height: 24,
    });
    let bytes = Launch {
        flags: flags
            | if control.is_some() {
                launch::WAIT_FOR_START
            } else {
                0
            },
        namespaces,
        oom_score_adj: process.oom_score_adj,
        seccomp: config
            .linux
            .seccomp
            .as_ref()
            .map(|policy| policy.compile())
            .transpose()?
            .unwrap_or_default(),
        devices: config
            .linux
            .resources
            .devices
            .into_iter()
            .map(DevicePolicy::normalize)
            .collect::<io::Result<_>>()?,
        port_start,
        ping_group_range,
        uid: process.user.uid,
        gid: process.user.gid,
        umask,
        width: size.width as u32,
        height: size.height as u32,
        cwd: process.cwd,
        hostname: config.hostname,
        argv: process.args,
        env: process.env,
        groups: process.user.additional_gids,
        mounts,
        limits: rlimits
            .into_iter()
            .map(|(resource, soft, hard)| launch::ResourceLimit {
                resource,
                soft,
                hard,
            })
            .collect(),
        capabilities: launch::Capabilities {
            present: cap_present,
            masks: cap_masks,
        },
        masked_paths: config.linux.masked_paths,
        readonly_paths: config.linux.readonly_paths,
    }
    .encode()
    .map_err(|error| invalid(error.to_string()))?;
    // Other annotations remain metadata, never host command execution/hooks.
    let directory = match control {
        Some(path) => path.to_owned(),
        None => {
            let nonce = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap_or_default()
                .as_nanos();
            std::env::temp_dir().join(format!("gflux-oci-{}-{nonce:x}", std::process::id()))
        }
    };
    // This private control export is writable only for PID-1's atomic result
    // publication. It never grants access to a caller's parent directory.
    exports.push(Export {
        tag: "gflux-control".into(),
        source: directory.clone(),
        read_only: false,
        cache: Cache::Exclusive,
        epoch: 1,
    });
    let manifest = Manifest {
        version: 1,
        exports,
        backend_cpu,
    };
    manifest.validate_resources(if monitor {
        gflux_abi::limits::MAX_PCI_DEVICES
    } else {
        MAX_MOUNTS + 2
    })?;
    crate::hostfs::validate_cache_aliases(&manifest.exports)?;
    fs::DirBuilder::new().mode(0o700).create(&directory)?;
    if let Some(control) = control {
        let state = control
            .parent()
            .ok_or_else(|| invalid("missing runtime state directory"))?;
        let mut metadata = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o400)
            .open(state.join("annotations.json"))?;
        serde_json::to_writer(&mut metadata, &config.annotations)?;
    }
    let mut launch = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o400)
        .open(directory.join("launch.bin"))?;
    launch.write_all(&bytes)?;
    launch.sync_all()?;
    Ok(Prepared {
        cgroup_path: config.linux.cgroups_path,
        manifest,
        directory,
        terminal: process.terminal,
        console_size: (size.width, size.height),
    })
}

impl Prepared {
    fn read_control(&self, name: &str, maximum: u64) -> io::Result<Option<String>> {
        let file = match OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
            .open(self.directory.join(name))
        {
            Ok(file) => file,
            Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
            Err(error) => return Err(error),
        };
        let metadata = file.metadata()?;
        if !metadata.is_file() || metadata.len() > maximum {
            return Err(invalid("init control records must be small regular files"));
        }
        let mut value = String::new();
        file.take(maximum + 1).read_to_string(&mut value)?;
        if value.len() as u64 > maximum {
            return Err(invalid("init control record grew beyond its bound"));
        }
        Ok(Some(value))
    }

    pub fn failure(&self) -> io::Result<Option<String>> {
        self.read_control("failed", 4096)
    }

    pub fn result(&self) -> io::Result<Option<u8>> {
        self.read_control("result", 64)?
            .map(|result| {
                result
                    .strip_prefix("exit ")
                    .and_then(|value| value.strip_suffix('\n'))
                    .and_then(|value| value.parse::<u8>().ok())
                    .ok_or_else(|| invalid("malformed workload exit result"))
            })
            .transpose()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn execution_images_require_explicit_immutable_readonly_root() {
        assert!(!immutable_exec(&BTreeMap::new(), true).unwrap());
        let mut annotations =
            BTreeMap::from([(EXEC_IMAGE_ANNOTATION.into(), "immutable-root".into())]);
        assert!(immutable_exec(&annotations, true).unwrap());
        assert!(immutable_exec(&annotations, false).is_err());
        annotations.insert(EXEC_IMAGE_ANNOTATION.into(), "readonly".into());
        assert!(immutable_exec(&annotations, true).is_err());
        annotations.clear();
        assert_eq!(
            root_cache(&annotations, false, false).unwrap(),
            Cache::Exclusive
        );
        annotations.insert(ROOT_CACHE_ANNOTATION.into(), "immutable".into());
        assert_eq!(
            root_cache(&annotations, true, false).unwrap(),
            Cache::Immutable
        );
        assert!(root_cache(&annotations, false, false).is_err());
        annotations.insert(ROOT_CACHE_ANNOTATION.into(), "exclusive".into());
        assert!(root_cache(&annotations, true, true).is_err());
        annotations.insert(ROOT_CACHE_ANNOTATION.into(), "unknown".into());
        assert!(root_cache(&annotations, true, false).is_err());
    }

    fn cache_mounts() -> Vec<Mount> {
        serde_json::from_str(
            r#"[
            {"destination":"/scratch","source":"/tmp","type":"bind","options":["bind","rw"]},
            {"destination":"/proc","source":"proc","type":"proc","options":[]}
        ]"#,
        )
        .unwrap()
    }

    #[test]
    fn bind_cache_is_explicit_and_destination_scoped() {
        let mounts = cache_mounts();
        assert!(
            bind_cache_policies(&BTreeMap::new(), &mounts)
                .unwrap()
                .is_empty()
        );
        let annotations = BTreeMap::from([(
            BIND_CACHE_ANNOTATION.into(),
            r#"[{"destination":"/scratch","cache":"exclusive"}]"#.into(),
        )]);
        let policies = bind_cache_policies(&annotations, &mounts).unwrap();
        assert_eq!(policies["/scratch"], Cache::Exclusive);
        let mut exports = Vec::new();
        let guest = normalize_mount(
            cache_mounts().remove(0),
            Path::new("/"),
            &mut exports,
            policies["/scratch"],
            false,
        )
        .unwrap();
        assert_eq!(guest.kind, launch::EXPORT_FILESYSTEM);
        assert_eq!(guest.data, "");
        assert_eq!(exports[0].cache, Cache::Exclusive);
        assert!(!exports[0].read_only);
        assert!(
            normalize_mount(
                cache_mounts().remove(0),
                Path::new("/"),
                &mut Vec::new(),
                Cache::Immutable,
                false
            )
            .is_err()
        );
        let mut ro = cache_mounts().remove(0);
        ro.options.push("ro".into());
        normalize_mount(ro, Path::new("/"), &mut exports, Cache::Immutable, false).unwrap();
        assert!(exports[1].read_only);
    }

    #[test]
    fn rejects_ambiguous_or_mistyped_bind_cache_annotations() {
        for json in [
            r#"[{"destination":"/missing","cache":"exclusive"}]"#,
            r#"[{"destination":"/proc","cache":"exclusive"}]"#,
            r#"[{"destination":"/scratch","cache":"unsafe"}]"#,
            r#"[{"destination":"/scratch","cache":"exclusive","writeback":true}]"#,
            r#"[{"destination":"/scratch","cache":"mutable"},{"destination":"/scratch","cache":"exclusive"}]"#,
            r#"{"/scratch":"exclusive"}"#,
        ] {
            let annotations = BTreeMap::from([(BIND_CACHE_ANNOTATION.into(), json.into())]);
            assert!(bind_cache_policies(&annotations, &cache_mounts()).is_err());
        }
        let annotations = BTreeMap::from([(
            BIND_CACHE_ANNOTATION.into(),
            r#"[{"destination":"/scratch","cache":"exclusive"}]"#.into(),
        )]);
        let mut mounts = cache_mounts();
        mounts.push(cache_mounts().remove(0));
        assert!(bind_cache_policies(&annotations, &mounts).is_err());
        mounts[2].destination = "/scratch/./".into();
        assert!(bind_cache_policies(&annotations, &mounts).is_err());
    }

    #[test]
    fn capability_fields_preserve_absent_versus_empty_and_validate_subsets() {
        assert_eq!(
            normalize_capabilities(None).unwrap(),
            (0, [0; CAP_SET_COUNT])
        );
        let empty: Capabilities =
            serde_json::from_str(r#"{"bounding":[],"effective":[]}"#).unwrap();
        assert_eq!(
            normalize_capabilities(Some(&empty)).unwrap().0,
            (1 << CAP_BOUNDING) | (1 << CAP_EFFECTIVE)
        );
        let cap: Capabilities = serde_json::from_str(r#"{"bounding":["CAP_SYS_NICE"],"permitted":["CAP_SYS_NICE"],"effective":["CAP_SYS_NICE"],"inheritable":["CAP_SYS_NICE"],"ambient":["CAP_SYS_NICE"]}"#).unwrap();
        assert_eq!(
            normalize_capabilities(Some(&cap)).unwrap(),
            (31, [1 << 23; CAP_SET_COUNT])
        );
        let high: Capabilities =
            serde_json::from_str(r#"{"bounding":["CAP_CHECKPOINT_RESTORE"]}"#).unwrap();
        assert_eq!(
            normalize_capabilities(Some(&high)).unwrap().1[CAP_BOUNDING],
            1 << 40
        );
        for json in [
            r#"{"effective":["CAP_KILL"],"permitted":[]}"#,
            r#"{"ambient":["CAP_CHOWN"],"inheritable":[]}"#,
            r#"{"permitted":["CAP_UNKNOWN"]}"#,
        ] {
            assert!(normalize_capabilities(Some(&serde_json::from_str(json).unwrap())).is_err());
        }
    }

    #[test]
    fn rlimits_preserve_u64_and_reject_invalid_policy() {
        let parse = |text: &str| serde_json::from_str::<Vec<ResourceLimit>>(text).unwrap();
        let limits = parse(
            r#"[{"type":"RLIMIT_NOFILE","soft":24,"hard":40},{"type":"RLIMIT_AS","soft":18446744073709551615,"hard":18446744073709551615}]"#,
        );
        assert_eq!(
            normalize_rlimits(&limits).unwrap(),
            vec![
                (libc::RLIMIT_NOFILE, 24, 40),
                (libc::RLIMIT_AS, u64::MAX, u64::MAX)
            ]
        );
        for text in [
            r#"[{"type":"RLIMIT_NOFILE","soft":41,"hard":40}]"#,
            r#"[{"type":"RLIMIT_UNKNOWN","soft":1,"hard":2}]"#,
            r#"[{"type":"RLIMIT_CORE","soft":0,"hard":0},{"type":"RLIMIT_CORE","soft":0,"hard":0}]"#,
        ] {
            assert!(normalize_rlimits(&parse(text)).is_err());
        }
        assert!(
            serde_json::from_str::<Vec<ResourceLimit>>(r#"[{"type":"RLIMIT_CORE","hard":0}]"#)
                .is_err()
        );
    }
    #[test]
    fn checks_container_paths() {
        assert!(container_path("/work").is_ok());
        assert!(container_path("/work/../outside").is_err());
        assert!(container_path("relative").is_err());
        assert!(container_path("/nul\0tail").is_err());
        assert!(validate_policy_paths(&["/proc/sys".into(), "/missing".into()]).is_ok());
        assert!(validate_policy_paths(&["../outside".into()]).is_err());
        assert!(validate_policy_paths(&vec!["/same".into(); MAX_STRINGS + 1]).is_err());
    }
}
