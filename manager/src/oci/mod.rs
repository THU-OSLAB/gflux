//! OCI preparation and authority admission. The guest init consumes a bounded,
//! versioned launch description and uses normal Linux syscalls.
pub mod admission;
pub(crate) mod attachments;
mod capabilities;
mod config;
mod devices;
mod limits;
mod mounts;
mod netns;
pub(crate) mod pod;

pub(crate) use netns::{SANDBOX_NETNS, StartNet};

use config::{Config, ConsoleSize};
use gflux_abi::launch::{self, Launch};
use platform::exports::{Cache, Export, Manifest};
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
    rlimits: Vec<(u32, u64, u64)>,
    capabilities: (u32, [u64; launch::CAP_SETS]),
    umask: u32,
}

struct Admitted {
    overlay: bool,
    attachment: Option<attachments::AttachmentRequest>,
    cpu_weight: Option<u32>,
    process: AdmittedProcess,
    namespaces: u32,
    netns: Option<netns::Plan>,
    port_start: Option<u16>,
    ping_group_range: Option<(u32, u32)>,
    cache: Cache,
}

/// Validate a bundle's OCI document without creating any runtime state. The
/// runtime shim calls this before it creates the runtime root or container dir.
pub(crate) fn validate(bundle: &Path, uos: bool) -> io::Result<()> {
    let base = fs::canonicalize(bundle)?;
    let config = Config::load(&base)?;
    admit(&config, uos).map(|_| ())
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
    Ok(AdmittedProcess {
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
        #[cfg(target_arch = "x86_64")]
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
    if bytes.len() >= gflux_abi::linux::agent::MESSAGE_MAX {
        return Err(invalid("exec process description exceeds 32 KiB"));
    }
    Ok(ExecRequest {
        bytes,
        terminal,
        console_size: (launch.width as u16, launch.height as u16),
    })
}

/// Every check and derived value that depends only on the OCI document.
fn admit(config: &Config, uos: bool) -> io::Result<Admitted> {
    admission::validate_device_rules(config)?;
    if uos && config.linux.cgroups_path.is_some() {
        return Err(invalid("cgroupsPath is available on the Linux host"));
    }
    if !pod::is_member(config)
        && (config.linux.resources.cpu.period.is_some()
            || config.linux.resources.cpu.quota.is_some()
            || config.linux.resources.memory.limit.is_some()
            || !config.linux.resources.unified.is_empty())
    {
        return Err(invalid("per-member resource controls require a Pod member"));
    }
    let cpu_weight = limits::cpu_weight(config.linux.resources.cpu.shares)?;
    if cpu_weight.is_some() && config.linux.cgroups_path.is_none() {
        return Err(invalid("cpu.shares requires a cgroupsPath"));
    }
    let process = admit_process(&config.process)?;
    if config.mounts.len() > MAX_MOUNTS {
        return Err(invalid("OCI mount limit exceeded"));
    }
    let (namespace_mask, netns) = if pod::is_member(config) {
        (pod::member_namespaces(config)?, None)
    } else {
        namespaces(&config.linux.namespaces, !uos)?
    };
    let (port_start, ping_group_range) = sysctls(&config.linux.sysctl, namespace_mask)?;
    admission::validate_policy_paths(&config.linux.masked_paths)?;
    admission::validate_policy_paths(&config.linux.readonly_paths)?;
    if !config.hostname.is_empty() && namespace_mask & libc::CLONE_NEWUTS as u32 == 0 {
        return Err(invalid("hostname requires a UTS namespace"));
    }
    let attachment = attachments::requested(config, uos)?;
    let overlay = attachment.is_some();
    let cache = admission::root_cache(&config.annotations, config.root.readonly || overlay)?;
    if overlay && cache == Cache::Mutable {
        return Err(invalid("overlay requires a stable root image"));
    }
    let _ = mounts::bind_cache_policies(&config.annotations, &config.mounts)?;
    Ok(Admitted {
        overlay,
        attachment,
        cpu_weight,
        process,
        namespaces: namespace_mask,
        netns,
        port_start,
        ping_group_range,
        cache,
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

/// Namespace set to create in the guest, plus how the OCI network namespace
/// is realized on the host. Only the Linux host has a host process that can
/// join a namespace; the uos host keeps the network namespace in the guest.
fn namespaces(
    entries: &[config::Namespace],
    allow_netns: bool,
) -> io::Result<(u32, Option<netns::Plan>)> {
    let mut namespaces: u32 = libc::CLONE_NEWNS as u32;
    let mut seen = std::collections::BTreeSet::new();
    let mut plan = None;
    for namespace in entries {
        if !seen.insert(namespace.kind.clone()) {
            return Err(invalid("duplicate namespace entries are unsupported"));
        }
        if let Some(path) = &namespace.path {
            if namespace.kind != "network" || !allow_netns {
                return Err(invalid("namespace joining is unsupported"));
            }
            admission::valid_string(path)?;
            if !Path::new(path).is_absolute() {
                return Err(invalid("network namespace path must be absolute"));
            }
            plan = Some(netns::Plan::Join(PathBuf::from(path)));
        } else if namespace.kind == "network" && allow_netns {
            plan = Some(netns::Plan::Create);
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

pub fn prepare(bundle: &Path, host_cpu: Option<usize>) -> io::Result<Prepared> {
    prepare_resources(bundle, host_cpu, true, None, None)
}

pub fn prepare_linux(bundle: &Path) -> io::Result<Prepared> {
    prepare_resources(bundle, None, false, None, None)
}

pub(crate) fn prepare_linux_created(bundle: &Path, directory: &Path) -> io::Result<Prepared> {
    prepare_resources(bundle, None, false, Some(directory), None)
}

pub(crate) fn prepare_member(
    bundle: &Path,
    directory: &Path,
    sandbox: &str,
    pid: i32,
) -> io::Result<Prepared> {
    prepare_resources(bundle, None, false, Some(directory), Some((sandbox, pid)))
}

fn prepare_resources(
    bundle: &Path,
    host_cpu: Option<usize>,
    uos: bool,
    control: Option<&Path>,
    member: Option<(&str, i32)>,
) -> io::Result<Prepared> {
    let base = fs::canonicalize(bundle)?;
    let config = Config::load(&base)?;
    if pod::is_member(&config) != member.is_some() {
        return Err(invalid("CRI member must use its owning Pod guest"));
    }
    if let Some((sandbox, pid)) = member {
        pod::check_joins(&config, sandbox, pid)?;
    }
    let admitted = admit(&config, uos)?;
    let overlay = admitted.overlay;
    let attachments: Vec<_> = admitted.attachment.into_iter().collect();
    let member_resources = pod::is_member(&config)
        .then(|| pod::resources(&config.linux.resources))
        .transpose()?;
    let pod_sandbox = !uos
        && control.is_some()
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
    let mut caches = mounts::bind_cache_policies(&config.annotations, &config.mounts)?;
    let mut mounts = Vec::new();
    for mount in config.mounts {
        let cache = caches.remove(&mount.destination).unwrap_or(if uos {
            Cache::Mutable
        } else {
            Cache::Exclusive
        });
        mounts.push(mounts::normalize_mount(
            mount,
            &base,
            &mut exports,
            cache,
            uos,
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
    platform::exports::validate_cache_aliases(&exports)?;
    if uos && exports.len() + 1 + usize::from(!terminal) > gflux_abi::platform::MAX_PCI_DEVICES {
        return Err(invalid("too many OCI host exports"));
    }
    if config.root.readonly {
        workload.flags |= FLAG_ROOT_RO;
    }
    if terminal {
        workload.flags |= FLAG_TERMINAL;
    }
    if control.is_some() {
        workload.flags |= launch::WAIT_FOR_START;
    }
    workload.namespaces = namespaces;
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
        host_cpu,
    };
    manifest.validate_resources(if uos {
        gflux_abi::platform::MAX_PCI_DEVICES
    } else {
        MAX_MOUNTS + 2
    })?;
    platform::exports::validate_cache_aliases(&manifest.exports)?;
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
    if let Some(resources) = member_resources {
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
        let (mask, plan) =
            namespaces(&[namespace("network", Some("/run/netns/test"))], true).unwrap();
        assert_ne!(mask & libc::CLONE_NEWNET as u32, 0);
        assert!(
            matches!(plan, Some(netns::Plan::Join(path)) if path.as_path() == Path::new("/run/netns/test"))
        );
    }

    #[test]
    fn a_network_namespace_without_a_path_is_created() {
        let (mask, plan) = namespaces(&[namespace("network", None)], true).unwrap();
        assert_ne!(mask & libc::CLONE_NEWNET as u32, 0);
        assert!(matches!(plan, Some(netns::Plan::Create)));
    }

    #[test]
    fn the_uos_host_keeps_the_namespace_in_the_guest() {
        let (mask, plan) = namespaces(&[namespace("network", None)], false).unwrap();
        assert_ne!(mask & libc::CLONE_NEWNET as u32, 0);
        assert!(plan.is_none());
    }

    #[test]
    fn rejects_joining_other_namespaces_and_relative_paths() {
        assert!(namespaces(&[namespace("mount", Some("/run/netns/test"))], true).is_err());
        assert!(namespaces(&[namespace("network", Some("run/netns/test"))], true).is_err());
        assert!(namespaces(&[namespace("network", Some("/run/netns/test"))], false).is_err());
        assert!(
            namespaces(
                &[namespace("network", None), namespace("network", None)],
                true
            )
            .is_err()
        );
    }
}
