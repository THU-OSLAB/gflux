//! OCI preparation and authority admission. The guest init consumes a bounded,
//! versioned launch description and uses normal Linux syscalls.
pub mod admission;
pub(crate) mod attachments;
mod capabilities;
mod config;
mod devices;
pub(crate) mod hooks;
mod idmap;
mod limits;
mod mounts;
mod netns;
pub(crate) mod pod;
mod scheduling;
mod storage;

pub(crate) use netns::{SANDBOX_NETNS, StartNet};

use admission::check_count;
use config::{Config, ConsoleSize};
use gflux_abi::launch::{self, Launch, MAX_MOUNTS, MAX_STRINGS};
use platform::exports::{Cache, Export, Manifest};
use std::collections::BTreeMap;
use std::fs::{self, OpenOptions};
use std::io::{self, Read, Write};
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

/// Resources prepared for one launch; the control directory holds the wire
/// description and the guest results.
pub struct Prepared {
    pub(crate) pod_namespaces: Option<u32>,
    pub(crate) oom_score_adj: Option<i32>,
    pub cgroup_path: Option<PathBuf>,
    pub(crate) cpu_weight: Option<u32>,
    pub manifest: Manifest,
    pub directory: PathBuf,
    /// How the container network namespace is realized; at start the manager
    /// copies its configuration into the guest.
    pub(crate) netns: Option<netns::Plan>,
    pub(crate) console_size: Option<(u16, u16)>,
    pub(crate) upper: Option<PathBuf>,
}

struct Admitted {
    upper: Option<PathBuf>,
    cpu_weight: Option<u32>,
    resources: gflux_abi::boot::CgroupResources,
    namespaces: u32,
    user_maps: Option<(String, String)>,
    netns: Option<netns::Plan>,
    port_start: Option<u16>,
    ping_group_range: Option<(u32, u32)>,
    cache: Cache,
    mount_caches: BTreeMap<String, Cache>,
}

/// One bounded read of config.json serves admission, Pod selection and the
/// supervisor. The private handoff is consumed before publishing any export.
pub(crate) struct Creation {
    pub(crate) sandbox: Option<String>,
    pub(crate) identity: gflux_hooks::Identity,
    pub(crate) hooks: Option<hooks::Hooks>,
    document: Vec<u8>,
}

impl Creation {
    pub(crate) fn read(bundle: &Path, id: &str) -> io::Result<Self> {
        let document = config::read(&bundle.join("config.json"))?;
        let config = Config::parse(&document)?;
        admit_container(&config)?;
        let sandbox = pod::owner(&config, id)?;
        admit_process(config.process)?;
        Ok(Self {
            sandbox,
            identity: gflux_hooks::Identity {
                oci_version: config.oci_version,
                id: id.to_owned(),
                bundle: bundle.to_owned(),
                annotations: config.annotations,
            },
            hooks: config.hooks,
            document,
        })
    }

    pub(crate) fn stage(&self, dir: &Path) -> io::Result<()> {
        OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o400)
            .open(dir.join("create.json"))?
            .write_all(&self.document)
    }
}

fn launch_config(base: &Path, control: Option<&Path>) -> io::Result<Config> {
    let Some(control) = control else {
        return Config::parse(&config::read(&base.join("config.json"))?);
    };
    let path = control
        .parent()
        .ok_or_else(|| invalid("missing runtime state directory"))?
        .join("create.json");
    let bytes = config::read(&path)?;
    fs::remove_file(path)?;
    Config::parse(&bytes)
}

/// Create and exec use the same process policy and launch defaults.
fn admit_process(mut process: config::Process) -> io::Result<Launch> {
    if let Some(score) = process.oom_score_adj
        && !(-1000..=1000).contains(&score)
    {
        return Err(invalid(format!(
            "process.oomScoreAdj {score} must be within -1000..=1000"
        )));
    }
    if process.args.first().is_none_or(String::is_empty) {
        return Err(invalid(
            "process.args must start with a nonempty executable name",
        ));
    }
    check_count("process.args", process.args.len(), MAX_STRINGS)?;
    check_count("process.env", process.env.len(), MAX_STRINGS)?;
    check_count(
        "process.user.additionalGids",
        process.user.additional_gids.len(),
        MAX_STRINGS,
    )?;
    admission::container_path(&process.cwd)?;
    for arg in &process.args {
        admission::valid_string(arg)?;
    }
    let mut has_library_path = false;
    for (index, entry) in process.env.iter().enumerate() {
        admission::valid_string(entry)?;
        let Some((name, _)) = entry.split_once('=').filter(|(key, _)| !key.is_empty()) else {
            return Err(invalid(format!("process.env[{index}] must be NAME=value")));
        };
        has_library_path |= name == "LD_LIBRARY_PATH";
    }
    if !has_library_path {
        if process.env.len() == MAX_STRINGS {
            return Err(invalid(format!(
                "process.env has {MAX_STRINGS} entries, set LD_LIBRARY_PATH or leave one slot for it"
            )));
        }
        process.env.push("LD_LIBRARY_PATH=/lib/x86_64-linux-gnu:/usr/lib/x86_64-linux-gnu:/lib64:/usr/lib64:/lib:/usr/lib".into());
    }
    if process.console_size.is_some() && !process.terminal {
        return Err(invalid("consoleSize requires terminal=true"));
    }
    let size = process.console_size.unwrap_or(ConsoleSize {
        width: 80,
        height: 24,
    });
    let umask = process.user.umask.unwrap_or(0o022);
    if umask > 0o777 {
        return Err(invalid(format!(
            "process.user.umask {umask:#o} exceeds 0o777"
        )));
    }
    let apparmor_profile = process.apparmor_profile.filter(|s| !s.is_empty());
    let selinux_label = process.selinux_label.filter(|s| !s.is_empty());
    if apparmor_profile.is_some() && selinux_label.is_some() {
        return Err(invalid(
            "AppArmor and SELinux require separate guest security modules",
        ));
    }
    if let Some(label) = apparmor_profile.as_ref().or(selinux_label.as_ref()) {
        admission::valid_string(label)?;
        if label.contains(['\n', '\r']) {
            return Err(invalid("security labels cannot contain line breaks"));
        }
    }
    let mut flags = 0;
    if process.terminal {
        flags |= launch::TERMINAL;
    }
    if process.no_new_privileges {
        flags |= launch::NO_NEW_PRIVILEGES;
    }
    Ok(Launch {
        flags,
        scheduler: process
            .scheduler
            .as_ref()
            .map(scheduling::Schedule::normalize)
            .transpose()?,
        io_priority: process
            .io_priority
            .as_ref()
            .map(scheduling::IoPriority::normalize)
            .transpose()?,
        apparmor_profile,
        selinux_label,
        oom_score_adj: process.oom_score_adj,
        uid: process.user.uid,
        gid: process.user.gid,
        umask,
        width: size.width,
        height: size.height,
        cwd: process.cwd,
        argv: process.args,
        env: process.env,
        groups: process.user.additional_gids,
        limits: limits::normalize_rlimits(&process.rlimits)?,
        capabilities: capabilities::normalize_capabilities(process.capabilities.as_ref())?,
        ..Launch::default()
    })
}

pub(crate) struct ExecRequest {
    pub(crate) bytes: Vec<u8>,
    pub(crate) console_size: Option<(u16, u16)>,
}

/// Read and encode an OCI `runtime exec` process description. Container-wide
/// namespace and mount fields stay empty because the guest agent obtains them
/// from the running workload.
pub(crate) fn exec_request(path: &Path) -> io::Result<ExecRequest> {
    let launch = admit_process(config::Process::load(path)?)?;
    let bytes = launch
        .encode()
        .map_err(|error| invalid(error.to_string()))?;
    if bytes.len() > gflux_abi::agent::DATA_MAX {
        return Err(invalid(format!(
            "exec process description is {} bytes, maximum is {}",
            bytes.len(),
            gflux_abi::agent::DATA_MAX
        )));
    }
    Ok(ExecRequest {
        bytes,
        console_size: launch.console_size(),
    })
}

/// Container-wide policy shared by create and supervisor preparation.
fn admit_container(config: &Config) -> io::Result<Admitted> {
    if let Some(hooks) = &config.hooks {
        hooks.validate()?;
    }
    check_count(
        "linux.resources.devices",
        config.linux.resources.devices.len(),
        launch::MAX_DEVICE_RULES,
    )?;
    check_count("linux.devices", config.linux.devices.len(), MAX_STRINGS)?;
    check_count("mounts", config.mounts.len(), MAX_MOUNTS)?;
    let mut resources = limits::cgroup(&config.linux.resources)?;
    let cpu_weight = limits::cpu_weight(config.linux.resources.cpu.shares)?;
    if cpu_weight.is_some() && config.linux.cgroups_path.is_none() {
        return Err(invalid("cpu.shares requires a cgroupsPath"));
    }
    if let (Some(weight), Some(unified)) = (cpu_weight, resources.cpu_weight)
        && weight != unified
    {
        return Err(invalid("conflicting cpu.shares and cpu.weight"));
    }
    let (namespace_mask, netns) = if pod::is_member(config) {
        resources.cpu_weight = resources.cpu_weight.or(cpu_weight);
        (pod::member_namespaces(config)?, None)
    } else {
        namespaces(&config.linux.namespaces)?
    };
    let user_maps = idmap::maps(&config.linux.uid_mappings, &config.linux.gid_mappings)?;
    if (namespace_mask & launch::NEWUSER != 0) != user_maps.is_some() {
        return Err(invalid(
            "private user namespace requires UID and GID mappings",
        ));
    }
    let (port_start, ping_group_range) = sysctls(&config.linux.sysctl, namespace_mask)?;
    admission::validate_policy_paths(&config.linux.masked_paths)?;
    admission::validate_policy_paths(&config.linux.readonly_paths)?;
    if !config.hostname.is_empty() && namespace_mask & libc::CLONE_NEWUTS as u32 == 0 {
        return Err(invalid("hostname requires a UTS namespace"));
    }
    let upper = attachments::requested(config)?;
    let overlay = upper.is_some();
    let cache = admission::root_cache(&config.annotations, config.root.readonly || overlay)?;
    if overlay && cache == Cache::Mutable {
        return Err(invalid("overlay requires a stable root image"));
    }
    let mount_caches = mounts::bind_cache_policies(&config.annotations, &config.mounts)?;
    Ok(Admitted {
        upper,
        cpu_weight,
        resources,
        namespaces: namespace_mask,
        user_maps,
        netns,
        port_start,
        ping_group_range,
        cache,
        mount_caches,
    })
}

/// Map OCI `linux.rootfsPropagation` to mount(2) flags. The guest mount
/// namespace never shares events with the host, so the value only shapes
/// propagation between mounts inside the workload, as it does under runc.
fn root_propagation(value: Option<&str>) -> io::Result<u64> {
    let Some(value) = value else {
        return Ok(0);
    };
    let (recursive, kind) = match value.strip_prefix('r') {
        Some(kind) if !kind.is_empty() => (libc::MS_REC, kind),
        _ => (0, value),
    };
    let flag = match kind {
        "shared" => libc::MS_SHARED,
        "slave" => libc::MS_SLAVE,
        "private" => libc::MS_PRIVATE,
        "unbindable" => libc::MS_UNBINDABLE,
        _ => return Err(invalid(format!("unsupported rootfsPropagation {value:?}"))),
    };
    Ok(flag | recursive)
}

const NAMESPACES: &[(&str, i32)] = &[
    ("mount", libc::CLONE_NEWNS),
    ("pid", libc::CLONE_NEWPID),
    ("user", libc::CLONE_NEWUSER),
    ("uts", libc::CLONE_NEWUTS),
    ("ipc", libc::CLONE_NEWIPC),
    ("network", libc::CLONE_NEWNET),
    ("cgroup", libc::CLONE_NEWCGROUP),
    ("time", libc::CLONE_NEWTIME),
];

/// Advertise hooks only when the runtime is configured to trust them.
pub(crate) fn features() -> serde_json::Value {
    let hooks: &[&str] = if hooks::trusted() {
        &[
            "prestart",
            "createRuntime",
            "createContainer",
            "startContainer",
            "poststart",
            "poststop",
        ]
    } else {
        &[]
    };
    serde_json::json!({
        "ociVersionMin":"1.0.0","ociVersionMax":"1.2.0",
        "hooks":hooks,
        "linux":{
            "namespaces":NAMESPACES.iter().map(|(name,_)| name).collect::<Vec<_>>(),
            "capabilities":capabilities::CAPABILITY_NAMES.as_slice(),
            "cgroup":{"v1":false,"v2":true,"systemd":false,"systemdUser":false},
            "mountExtensions":{"idmap":{"enabled":true}},
            "seccomp":{"enabled":true},
            "apparmor":{"enabled":true},
            "selinux":{"enabled":true}
        }
    })
}

/// Namespace set to create in the guest, plus how the OCI network namespace
/// is realized by the host process.
fn namespaces(entries: &[config::Namespace]) -> io::Result<(u32, Option<netns::Plan>)> {
    let mut namespaces: u32 = libc::CLONE_NEWNS as u32;
    let mut seen = std::collections::BTreeSet::new();
    let mut plan = None;
    for namespace in entries {
        if !seen.insert(&namespace.kind) {
            return Err(invalid("duplicate namespace entries are unsupported"));
        }
        if let Some(path) = &namespace.path {
            if namespace.kind != "network" {
                return Err(invalid("namespace joining is unsupported"));
            }
            admission::valid_string(path)?;
            if !Path::new(path).is_absolute() {
                return Err(invalid("network namespace path must be absolute"));
            }
            plan = Some(netns::Plan::Join(PathBuf::from(path)));
        } else if namespace.kind == "network" {
            plan = Some(netns::Plan::Create);
        }
        let (_, flag) = NAMESPACES
            .iter()
            .find(|(name, _)| *name == namespace.kind)
            .ok_or_else(|| invalid(format!("unsupported namespace {}", namespace.kind)))?;
        namespaces |= *flag as u32;
    }
    Ok((namespaces, plan))
}

/// Network sysctls derived from the OCI document.
type SysctlPolicy = (Option<u16>, Option<(u32, u32)>);

fn sysctls(
    sysctl: &std::collections::BTreeMap<String, String>,
    namespaces: u32,
) -> io::Result<SysctlPolicy> {
    let mut port_start = None;
    let mut ping_group_range = None;
    for (key, value) in sysctl {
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
    Ok((port_start, ping_group_range))
}

pub(crate) fn prepare_resources(
    bundle: &Path,
    control: Option<&Path>,
    member: Option<(&str, i32)>,
) -> io::Result<Prepared> {
    let base = fs::canonicalize(bundle)?;
    let config = launch_config(&base, control)?;
    if pod::is_member(&config) != member.is_some() {
        return Err(invalid("CRI member must use its owning Pod guest"));
    }
    if let Some((sandbox, pid)) = member {
        pod::check_joins(&config, sandbox, pid)?;
    }
    let admitted = admit_container(&config)?;
    let mut workload = admit_process(config.process)?;
    let resources = admitted.resources;
    let pod_sandbox = control.is_some()
        && config
            .annotations
            .get(pod::CONTAINER_TYPE)
            .is_some_and(|kind| kind == "sandbox");
    if pod_sandbox
        && control
            .and_then(Path::parent)
            .and_then(Path::file_name)
            .and_then(|id| id.to_str())
            != config.annotations.get(pod::SANDBOX_ID).map(String::as_str)
    {
        return Err(invalid("CRI sandbox ID does not match the OCI container"));
    }
    // An ungated Linux run-bundle has no caller to configure a new sandbox
    // between create and start. Keep its workload-private guest namespace.
    let netns = if control.is_some() {
        admitted.netns
    } else {
        if matches!(admitted.netns, Some(netns::Plan::Join(_))) {
            return Err(invalid(
                "joining a network namespace requires OCI create/start",
            ));
        }
        None
    };
    let root_cache = if admitted.upper.is_some() {
        if control.is_none() {
            return Err(invalid("persistent overlay requires OCI create"));
        }
        workload.flags |= launch::ROOT_OVERLAY;
        Cache::Immutable
    } else if control.is_some() {
        Cache::Mutable
    } else {
        admitted.cache
    };
    let root = admission::authorized_source(&base.join(config.root.path))?;
    let mut exports = vec![Export {
        tag: "gflux-root".into(),
        source: root,
        read_only: config.root.readonly || admitted.upper.is_some(),
        recursive: false,
        cache: root_cache,
        epoch: 1,
    }];
    let mut caches = admitted.mount_caches;
    for mount in config.mounts {
        let cache = caches
            .remove(&mount.destination)
            .unwrap_or(Cache::Exclusive);
        workload.mounts.push(mounts::normalize_mount(
            mount,
            &base,
            &mut exports,
            cache,
            admitted.user_maps.as_ref(),
        )?);
    }
    if (member.is_some() || pod_sandbox)
        && let Some(runtime) = control.and_then(Path::parent).and_then(Path::parent)
        && exports
            .iter()
            .any(|e| e.source.starts_with(runtime) || runtime.starts_with(&e.source))
    {
        return Err(invalid("Pod export overlaps private runtime state"));
    }
    if config.root.readonly {
        workload.flags |= launch::ROOT_READONLY;
    }
    if control.is_some() {
        workload.flags |= launch::WAIT_FOR_START;
    }
    if member.is_none() && resources != Default::default() {
        workload.flags |= launch::GUEST_LIMITS;
    }
    if let Some(hooks) = &config.hooks {
        if control.is_none() {
            return Err(invalid("hooks require OCI create/start"));
        }
        if hooks.needs_gate() {
            workload.flags |= launch::HOOKS;
        }
    }
    workload.namespaces = admitted.namespaces;
    if let Some((uid, gid)) = admitted.user_maps {
        workload.uid_map = uid;
        workload.gid_map = gid;
    }
    workload.seccomp = config
        .linux
        .seccomp
        .as_ref()
        .map(|policy| policy.compile())
        .transpose()?
        .unwrap_or_default();
    workload.devices = config
        .linux
        .resources
        .devices
        .into_iter()
        .map(devices::DevicePolicy::normalize)
        .collect::<io::Result<_>>()?;
    workload.device_nodes = config
        .linux
        .devices
        .into_iter()
        .map(devices::DeviceNode::normalize)
        .collect::<io::Result<_>>()?;
    workload.port_start = admitted.port_start;
    workload.ping_group_range = admitted.ping_group_range;
    workload.hostname = config.hostname;
    workload.masked_paths = config.linux.masked_paths;
    workload.readonly_paths = config.linux.readonly_paths;
    workload.root_propagation = root_propagation(config.linux.rootfs_propagation.as_deref())?;
    let bytes = workload
        .encode()
        .map_err(|error| invalid(error.to_string()))?;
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
        recursive: false,
        cache: Cache::Mutable,
        epoch: 1,
    });
    if let Some(upper) = &admitted.upper
        && exports
            .iter()
            .any(|export| upper.starts_with(&export.source) || export.source.starts_with(upper))
    {
        return Err(invalid("rootfs upper overlaps a workload export"));
    }
    let manifest = Manifest {
        version: 1,
        exports,
    };
    manifest.validate_resources(MAX_MOUNTS + 2)?;
    platform::exports::validate_cache_aliases(&manifest.exports)?;
    fs::DirBuilder::new().mode(0o700).create(&directory)?;
    if let Some(hooks) = config.hooks
        && hooks.needs_gate()
    {
        let id = directory
            .parent()
            .and_then(Path::file_name)
            .and_then(|id| id.to_str())
            .ok_or_else(|| invalid("missing runtime container ID"))?;
        hooks.stage(
            &directory,
            gflux_hooks::Identity {
                oci_version: config.oci_version,
                id: id.to_owned(),
                bundle: base,
                annotations: config.annotations,
            },
        )?;
    }
    if member.is_some() || workload.flags & launch::GUEST_LIMITS != 0 {
        let file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o400)
            .open(directory.join("resources.json"))?;
        serde_json::to_writer(file, &resources)?;
    }
    let mut launch = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o400)
        .open(directory.join("launch.bin"))?;
    launch.write_all(&bytes)?;
    launch.sync_all()?;
    Ok(Prepared {
        pod_namespaces: pod_sandbox.then_some(workload.namespaces),
        oom_score_adj: workload.oom_score_adj,
        cgroup_path: config.linux.cgroups_path,
        cpu_weight: admitted.cpu_weight,
        manifest,
        directory,
        netns,
        console_size: workload.console_size(),
        upper: admitted.upper,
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

    fn process() -> config::Process {
        serde_json::from_str(r#"{"args":["/bin/true"],"cwd":"/","user":{"uid":1,"gid":2}}"#)
            .unwrap()
    }

    #[test]
    fn library_path_uses_one_free_slot_and_respects_explicit_empty_values() {
        let mut input = process();
        input.env = vec!["X=LD_LIBRARY_PATH=".into(); MAX_STRINGS - 1];
        let launch = admit_process(input).unwrap();
        assert_eq!(launch.env.len(), MAX_STRINGS);
        assert!(launch.env.last().unwrap().starts_with("LD_LIBRARY_PATH=/"));

        let mut full = process();
        full.env = vec!["X=1".into(); MAX_STRINGS];
        assert!(admit_process(full).is_err());

        let mut explicit = process();
        explicit.env = vec!["X=1".into(); MAX_STRINGS];
        explicit.env[0] = "LD_LIBRARY_PATH=".into();
        let launch = admit_process(explicit).unwrap();
        assert_eq!(launch.env.len(), MAX_STRINGS);
        assert_eq!(launch.env[0], "LD_LIBRARY_PATH=");
    }

    #[test]
    fn process_preserves_zero_and_ignores_empty_labels() {
        let mut input = process();
        input.user.umask = Some(0);
        input.oom_score_adj = Some(0);
        input.apparmor_profile = Some(String::new());
        input.selinux_label = Some("app_t".into());
        input.terminal = true;
        input.no_new_privileges = true;
        let launch = admit_process(input).unwrap();
        assert_eq!(launch.flags, launch::TERMINAL | launch::NO_NEW_PRIVILEGES);
        assert_eq!(launch.console_size(), Some((80, 24)));
        assert_eq!(launch.umask, 0);
        assert_eq!(launch.oom_score_adj, Some(0));
        assert_eq!(launch.apparmor_profile, None);
        assert_eq!(launch.selinux_label.as_deref(), Some("app_t"));
        assert_eq!(Launch::decode(&launch.encode().unwrap()).unwrap(), launch);
    }

    fn namespace(kind: &str, path: Option<&str>) -> config::Namespace {
        config::Namespace {
            kind: kind.into(),
            path: path.map(Into::into),
        }
    }

    #[test]
    fn admits_a_network_namespace_path() {
        let (mask, plan) = namespaces(&[namespace("network", Some("/run/netns/test"))]).unwrap();
        assert_ne!(mask & libc::CLONE_NEWNET as u32, 0);
        assert!(
            matches!(plan, Some(netns::Plan::Join(path)) if path.as_path() == Path::new("/run/netns/test"))
        );
    }

    #[test]
    fn a_network_namespace_without_a_path_is_created() {
        let (mask, plan) = namespaces(&[namespace("network", None)]).unwrap();
        assert_ne!(mask & libc::CLONE_NEWNET as u32, 0);
        assert!(matches!(plan, Some(netns::Plan::Create)));
    }

    #[test]
    fn rejects_joining_other_namespaces_and_relative_paths() {
        assert!(namespaces(&[namespace("mount", Some("/run/netns/test"))]).is_err());
        assert!(namespaces(&[namespace("network", Some("run/netns/test"))]).is_err());
        assert!(namespaces(&[namespace("network", None), namespace("network", None)]).is_err());
    }
}
