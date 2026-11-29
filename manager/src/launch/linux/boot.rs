//! Backend boot description built from one prepared OCI launch.
use super::options::{Options, invalid, path};
use crate::exports::{Cache, FileExport};
use crate::oci;
use gflux_abi::boot::{HostMount, LinuxBoot};
use gflux_abi::launch;
use gflux_abi::linux::guest_image::Description;
use std::fs;
use std::io;

pub(super) fn boot(
    options: &Options,
    prepared: &oci::Prepared,
    description: &Description,
) -> io::Result<(LinuxBoot, Vec<FileExport>)> {
    if options.cpus.is_empty() || options.cpus.len() > description.max_cpus as usize {
        return Err(invalid("invalid Linux CPU placement"));
    }
    let launch = launch::Launch::decode(&fs::read(prepared.directory.join("launch.bin"))?)
        .map_err(|error| invalid(&error.to_string()))?;
    let mut mounts = Vec::new();
    let mut file_exports = Vec::new();
    for export in &prepared.manifest.exports {
        if export.cache == Cache::Mutable {
            return Err(invalid(
                "native hostfs needs exclusive or immutable export caching",
            ));
        }
        let source = if launch
            .mounts
            .iter()
            .any(|m| m.source == export.tag && m.kind == launch::FILE_EXPORT)
        {
            let stage = prepared.directory.join(format!("file-{}", export.tag));
            file_exports.push(FileExport::prepare(&export.source, &stage)?);
            path(&stage)?
        } else {
            path(&export.source)?
        };
        mounts.push(HostMount {
            source,
            target: if export.tag == "gflux-control" {
                "/gflux-control".into()
            } else {
                format!("/gflux-exports/{}", export.tag)
            },
            readonly: export.read_only,
        });
    }
    let init = fs::canonicalize(&options.init)?;
    if !init.is_file() {
        return Err(invalid("--init must name the built gflux-init executable"));
    }
    mounts.push(HostMount {
        source: path(init.parent().unwrap())?,
        target: "/gflux-bootstrap".into(),
        readonly: true,
    });
    mounts.push(HostMount {
        source: path(&options.runtime)?,
        target: "/gflux-runtime".into(),
        readonly: true,
    });
    let program = format!(
        "/gflux-bootstrap/{}",
        init.file_name()
            .unwrap()
            .to_str()
            .ok_or_else(|| invalid("init filename"))?
    );
    Ok((
        LinuxBoot {
            version: 1,
            kernel: path(&options.kernel)?,
            // Init installs the selected libc at the workload's ordinary ELF
            // paths. A bootstrap-only interpreter override would outlive chroot.
            interpreter: String::new(),
            arguments: vec![program.clone(), "--transport".into(), "linux".into()],
            program,
            environment: vec!["PATH=/bin:/usr/bin".into()],
            cpus: options.cpus.clone(),
            timer_cpu: options.timer_cpu,
            memory_bytes: options.memory,
            oom_score_adj: launch.oom_score_adj,
            dma_bytes: 0,
            counter_hz: options.counter_hz,
            command_line: "console=flux_cons0".into(),
            diagnostics: Some(
                options
                    .console_log
                    .as_deref()
                    .unwrap_or(&prepared.directory.join("console.log"))
                    .display()
                    .to_string(),
            ),
            mounts,
        },
        file_exports,
    ))
}
