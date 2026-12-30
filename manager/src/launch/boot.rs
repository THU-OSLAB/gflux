//! Host boot description built from one prepared OCI launch.
use std::fs;
use std::io::{self, Write};
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::os::unix::fs::OpenOptionsExt;

use gflux_abi::boot::{
    ATTACHMENTS_VERSION, Attachment, AttachmentDocument, HostExport, LinuxBoot, UPPER_FSTYPE,
};
use gflux_abi::guest_image::Description;
use platform::exports::{Cache, tree};

use crate::launch::options::{Options, invalid, path};
use crate::oci;

/// Describe the host boot and open the detached tree of every export; the
/// trees must reach the host process with their descriptor numbers intact.
pub(super) fn boot(
    options: &Options,
    prepared: &oci::Prepared,
    description: &Description,
    agent: Option<RawFd>,
) -> io::Result<(LinuxBoot, Vec<OwnedFd>)> {
    if options.cpus.is_empty() || options.cpus.len() > description.max_cpus as usize {
        return Err(invalid("invalid Linux CPU placement"));
    }
    let mut exports = Vec::new();
    let mut trees = Vec::new();
    let mut add = |tag: &str,
                   source: &std::path::Path,
                   readonly: bool,
                   shared: bool,
                   recursive: bool,
                   target: Option<&str>| {
        let tree = tree::detach(source, readonly, recursive)?;
        exports.push(HostExport {
            tag: tag.into(),
            fd: tree.as_raw_fd(),
            target: target.map(Into::into),
            readonly,
            shared,
        });
        trees.push(tree);
        io::Result::Ok(())
    };
    for export in &prepared.manifest.exports {
        if prepared.pod_namespaces.is_some() && export.tag == "gflux-control" {
            continue;
        }
        let target = (export.tag == "gflux-control").then_some("/gflux-control");
        add(
            &export.tag,
            &export.source,
            export.read_only,
            export.cache == Cache::Mutable,
            export.recursive,
            target,
        )?;
    }
    let init = fs::canonicalize(&options.init)?;
    if !init.is_file() {
        return Err(invalid("--init must name the built gflux-init executable"));
    }
    add(
        "gflux-bootstrap",
        init.parent().unwrap(),
        true,
        false,
        false,
        Some("/gflux-bootstrap"),
    )?;
    if let Some(namespaces) = prepared.pod_namespaces {
        let view = super::pod::create(&prepared.directory, namespaces)?;
        exports.push(HostExport {
            tag: "gflux-pod".into(),
            fd: view.as_raw_fd(),
            target: Some("/gflux-pod".into()),
            readonly: false,
            shared: true,
        });
        trees.push(view);
    }
    let program = format!(
        "/gflux-bootstrap/{}",
        init.file_name()
            .unwrap()
            .to_str()
            .ok_or_else(|| invalid("init filename"))?
    );
    let mut command_line = match agent {
        Some(fd) => format!("console=gflux_cons0 gflux.agent={fd}"),
        None => "console=gflux_cons0".into(),
    };
    // OCI names a profile or label. The runtime supplies the policy file.
    let policy = match (
        std::env::var_os("GFLUX_APPARMOR_POLICY"),
        std::env::var_os("GFLUX_SELINUX_POLICY"),
    ) {
        (Some(path), None) => Some(("apparmor", path)),
        (None, Some(path)) => Some(("selinux", path)),
        (None, None) => None,
        _ => return Err(invalid("select one guest policy module")),
    };
    if let Some((name, source)) = policy {
        let mut dest = fs::File::create_new(prepared.directory.join(format!("{name}.policy")))?;
        let mut input = fs::File::open(source)?;
        let meta = input.metadata()?;
        if !meta.is_file() || !(1..=64 * 1024 * 1024).contains(&meta.len()) {
            return Err(invalid(
                "expected a compiled guest policy file of at most 64 MiB",
            ));
        }
        io::copy(&mut input, &mut dest)?;
        command_line.push_str(&format!(
            " lsm=landlock,lockdown,yama,loadpin,safesetid,{name},bpf"
        ));
    }
    if let Some(upper) = &prepared.upper {
        let device = oci::attachments::open(upper)?;
        let attachment = Attachment {
            id: 1,
            role: "upper".into(),
            target: "/gflux-upper".into(),
            kind: "block".into(),
            fstype: UPPER_FSTYPE.into(),
            readonly: false,
        };
        command_line.push_str(&format!(
            " gflux.attach={}:{}",
            attachment.id,
            device.as_raw_fd()
        ));
        trees.push(device.into());
        let mut file = fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o400)
            .open(prepared.directory.join("attachments.json"))?;
        file.write_all(&serde_json::to_vec(&AttachmentDocument {
            version: ATTACHMENTS_VERSION,
            attachments: vec![attachment],
        })?)?;
        file.sync_all()?;
    }
    if prepared.netns.is_some() {
        // Init selects the backend after the caller configures the sandbox.
        command_line.push_str(" gflux_net.ifname=");
    } else {
        // The stage-1 static path: gflux_net.ifname selects the host
        // interface behind the guest netdev and init applies the address.
        for (option, token) in [
            (&options.net_ifname, "gflux_net.ifname"),
            (&options.net_addr, "gflux_net.addr"),
            (&options.net_gateway, "gflux_net.gateway"),
        ] {
            if let Some(value) = option {
                command_line.push_str(&format!(" {token}={value}"));
            }
        }
    }
    let mut arguments = vec![program.clone()];
    if prepared.pod_namespaces.is_some() {
        arguments.push("--pod".into());
    }
    Ok((
        LinuxBoot {
            version: 1,
            kernel: path(&options.kernel)?,
            interpreter: String::new(),
            arguments,
            program,
            environment: vec!["PATH=/bin:/usr/bin".into()],
            cpus: options.cpus.clone(),
            memory_bytes: options.memory,
            oom_score_adj: prepared.oom_score_adj,
            counter_hz: options.counter_hz,
            command_line,
            packet_network: prepared.netns.is_some() || options.net_ifname.is_some(),
            diagnostics: Some(
                options
                    .console_log
                    .as_deref()
                    .unwrap_or(&prepared.directory.join("console.log"))
                    .display()
                    .to_string(),
            ),
            exports,
        },
        trees,
    ))
}
