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

use config::{Config, ConsoleSize};
use gflux_abi::launch::{self, Launch};
use platform::exports::{Cache, Export, Manifest};
use std::collections::BTreeMap;
use std::fs::{self, OpenOptions};
use std::io::{self, Read, Write};
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

const MAX_STRINGS: usize = 1024;
pub(super) const MAX_MOUNTS: usize = 64;
const FLAG_ROOT_RO: u32 = 1;
const FLAG_TERMINAL: u32 = 2;
const FLAG_NO_NEW_PRIVS: u32 = 4;

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

/// Resources prepared for one launch; the control directory holds the wire
/// description and the guest results.
pub struct Prepared {
    pub(crate) pod_sandbox: bool,
    pub cgroup_path: Option<PathBuf>,
    pub(crate) cpu_weight: Option<u32>,
    pub manifest: Manifest,
    pub directory: PathBuf,
    pub terminal: bool,
    /// How the container network namespace is realized; at start the manager
    /// copies its configuration into the guest.
    pub(crate) netns: Option<netns::Plan>,
    pub(crate) console_size: (u16, u16),
    pub(crate) attachments: Vec<attachments::AttachmentRequest>,
}

/// Process policy checks and derived values, shared by the workload and exec.
struct AdmittedProcess {
    scheduler: Option<launch::Scheduler>,
    io_priority: Option<u32>,
    rlimits: Vec<(u32, u64, u64)>,
    capabilities: (u32, [u64; launch::CAP_SETS]),
    umask: u32,
}

struct Admitted {
    overlay: bool,
    attachment: Option<attachments::AttachmentRequest>,
    cpu_weight: Option<u32>,
    resources: gflux_abi::boot::CgroupResources,
    process: AdmittedProcess,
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
        admit(&config)?;
        Ok(Self {
            sandbox: pod::owner(&config, id)?,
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

fn admit_process(process: &config::Process) -> io::Result<AdmittedProcess> {
    if process
        .oom_score_adj
        .is_some_and(|score| !(-1000..=1000).contains(&score))
    {
        return Err(invalid("process.oomScoreAdj must be within -1000..=1000"));
    }
    let rlimits = limits::normalize_rlimits(&process.rlimits)?;
    let capabilities = capabilities::normalize_capabilities(process.capabilities.as_ref())?;
    if process.args.is_empty()
        || process.args[0].is_empty()
        || process.args.len() > MAX_STRINGS
        || process.env.len() > MAX_STRINGS
        || process.user.additional_gids.len() > MAX_STRINGS
    {
        return Err(invalid("OCI argument/environment/group limits exceeded"));
    }
    admission::container_path(&process.cwd)?;
    for value in process.args.iter().chain(&process.env) {
        admission::valid_string(value)?;
    }
    for value in &process.env {
        if !value
            .split_once('=')
            .is_some_and(|(name, _)| !name.is_empty())
        {
            return Err(invalid("OCI environment entries must be NAME=value"));
        }
    }
    let has_library_path = process
        .env
        .iter()
        .any(|value| value.starts_with("LD_LIBRARY_PATH="));
    if !has_library_path && process.env.len() == MAX_STRINGS {
        return Err(invalid("no room for runtime library path"));
    }
    if process.console_size.is_some() && !process.terminal {
        return Err(invalid("consoleSize requires terminal=true"));
    }
    let umask = process.user.umask.unwrap_or(0o022);
    if umask > 0o777 {
        return Err(invalid("invalid process user umask"));
    }
    for value in process
        .apparmor_profile
        .iter()
        .chain(&process.selinux_label)
    {
        admission::valid_string(value)?;
        if value.contains(['\n', '\r']) {
            return Err(invalid("invalid security label"));
        }
    }
    if process
        .apparmor_profile
        .as_ref()
        .is_some_and(|s| !s.is_empty())
        && process
            .selinux_label
            .as_ref()
            .is_some_and(|s| !s.is_empty())
    {
        return Err(invalid(
            "AppArmor and SELinux require separate guest security modules",
        ));
    }
    Ok(AdmittedProcess {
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
        rlimits,
        capabilities,
        umask,
    })
}

/// Encode only one process for the resident guest exec agent.
fn process_launch(mut process: config::Process, admitted: AdmittedProcess) -> Launch {
    if !process
        .env
        .iter()
        .any(|value| value.starts_with("LD_LIBRARY_PATH="))
    {
        process.env.push("LD_LIBRARY_PATH=/lib/x86_64-linux-gnu:/usr/lib/x86_64-linux-gnu:/lib64:/usr/lib64:/lib:/usr/lib".into());
    }
    let size = process.console_size.unwrap_or(ConsoleSize {
        width: 80,
        height: 24,
    });
    Launch {
        flags: (if process.terminal { FLAG_TERMINAL } else { 0 })
            | if process.no_new_privileges {
                FLAG_NO_NEW_PRIVS
            } else {
                0
            },
        scheduler: admitted.scheduler,
        io_priority: admitted.io_priority,
        apparmor_profile: process.apparmor_profile.filter(|s| !s.is_empty()),
        selinux_label: process.selinux_label.filter(|s| !s.is_empty()),
        oom_score_adj: process.oom_score_adj,
        uid: process.user.uid,
        gid: process.user.gid,
        umask: admitted.umask,
        width: size.width as u32,
        height: size.height as u32,
        cwd: process.cwd,
        argv: process.args,
        env: process.env,
        groups: process.user.additional_gids,
        limits: admitted
            .rlimits
            .into_iter()
            .map(|(resource, soft, hard)| launch::ResourceLimit {
                resource,
                soft,
                hard,
            })
            .collect(),
        capabilities: launch::Capabilities {
            present: admitted.capabilities.0,
            masks: admitted.capabilities.1,
        },
        ..Launch::default()
    }
}

pub(crate) struct ExecRequest {
    pub(crate) bytes: Vec<u8>,
    pub(crate) terminal: bool,
    pub(crate) console_size: (u16, u16),
}

/// Read and encode an OCI `runtime exec` process description. Container-wide
/// namespace and mount fields stay empty because the guest agent obtains them
/// from the running workload.
pub(crate) fn exec_request(path: &Path) -> io::Result<ExecRequest> {
    let process = config::Process::load(path)?;
    let admitted = admit_process(&process)?;
    let terminal = process.terminal;
    let launch = process_launch(process, admitted);
    let bytes = launch
        .encode()
        .map_err(|error| invalid(error.to_string()))?;
    if bytes.len() >= gflux_abi::agent::MESSAGE_MAX {
        return Err(invalid("exec process description exceeds 32 KiB"));
    }
    Ok(ExecRequest {
        bytes,
        terminal,
        console_size: (launch.width as u16, launch.height as u16),
    })
}

/// Every check and derived value that depends only on the OCI document.
fn admit(config: &Config) -> io::Result<Admitted> {
    if let Some(hooks) = &config.hooks {
        hooks.validate()?;
    }
    admission::validate_device_rules(config)?;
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
    if pod::is_member(config) {
        resources.cpu_weight = resources.cpu_weight.or(cpu_weight);
    }
    let process = admit_process(&config.process)?;
    if config.mounts.len() > MAX_MOUNTS {
        return Err(invalid("OCI mount limit exceeded"));
    }
    let (namespace_mask, netns) = if pod::is_member(config) {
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
    let attachment = attachments::requested(config)?;
    let overlay = attachment.is_some();
    let cache = admission::root_cache(&config.annotations, config.root.readonly || overlay)?;
    if overlay && cache == Cache::Mutable {
        return Err(invalid("overlay requires a stable root image"));
    }
    let mount_caches = mounts::bind_cache_policies(&config.annotations, &config.mounts)?;
    Ok(Admitted {
        overlay,
        attachment,
        cpu_weight,
        resources,
        process,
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

/// Describe supported OCI inputs. Hook admission depends on operator policy.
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
            "capabilities":capabilities::CAPABILITY_NAMES,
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
        if !seen.insert(namespace.kind.clone()) {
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
    let admitted = admit(&config)?;
    let overlay = admitted.overlay;
    let attachments: Vec<_> = admitted.attachment.into_iter().collect();
    let resources = admitted.resources;
    let pod_sandbox = control.is_some()
        && config
            .annotations
            .get("io.kubernetes.cri.container-type")
            .is_some_and(|kind| kind == "sandbox");
    if pod_sandbox
        && control
            .and_then(Path::parent)
            .and_then(Path::file_name)
            .and_then(|id| id.to_str())
            != config
                .annotations
                .get("io.kubernetes.cri.sandbox-id")
                .map(String::as_str)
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
    let terminal = config.process.terminal;
    let mut workload = process_launch(config.process, admitted.process);
    let namespaces = admitted.namespaces;
    let cache = admitted.cache;
    let root_cache = if overlay {
        if control.is_none() {
            return Err(invalid("persistent overlay requires OCI create"));
        }
        workload.flags |= launch::ROOT_OVERLAY;
        Cache::Immutable
    } else if control.is_some() {
        Cache::Mutable
    } else {
        cache
    };
    let root = admission::authorized_source(&base.join(config.root.path))?;
    let mut exports = vec![Export {
        tag: "gflux-root".into(),
        source: root,
        read_only: config.root.readonly || overlay,
        recursive: false,
        cache: root_cache,
        epoch: 1,
    }];
    let mut caches = admitted.mount_caches;
    let mut mounts = Vec::new();
    for mount in config.mounts {
        let cache = caches
            .remove(&mount.destination)
            .unwrap_or(Cache::Exclusive);
        mounts.push(mounts::normalize_mount(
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
        workload.flags |= FLAG_ROOT_RO;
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
    workload.namespaces = namespaces;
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
    workload.mounts = mounts;
    workload.masked_paths = config.linux.masked_paths;
    workload.readonly_paths = config.linux.readonly_paths;
    workload.root_propagation = root_propagation(config.linux.rootfs_propagation.as_deref())?;
    let bytes = workload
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
        recursive: false,
        cache: Cache::Mutable,
        epoch: 1,
    });
    for attachment in &attachments {
        if exports.iter().any(|export| {
            attachment.source.starts_with(&export.source)
                || export.source.starts_with(&attachment.source)
        }) {
            return Err(invalid("rootfs upper overlaps a workload export"));
        }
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
        pod_sandbox,
        cgroup_path: config.linux.cgroups_path,
        cpu_weight: admitted.cpu_weight,
        manifest,
        directory,
        terminal,
        netns,
        console_size: (workload.width as u16, workload.height as u16),
        attachments,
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
