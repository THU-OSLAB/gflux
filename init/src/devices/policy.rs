//! cgroup placement of the workload and attachment of its compiled device filter.
use crate::mount;
use crate::syscall::{check, fd};
use gflux_abi::launch::DeviceRule;
use std::fs::{self, File};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};
use std::path::Path;

const ROOT: &str = "/gflux-cgroup";
const POLICY: &str = "/gflux-cgroup/policy";

const PROG_LOAD: u32 = 5;
const PROG_ATTACH: u32 = 8;
const CGROUP_DEVICE_PROGRAM: u32 = 15;
const CGROUP_DEVICE_ATTACH: u32 = 6;

/// Holds the policy cgroup open across the child's cgroup namespace transition.
pub struct DeviceGroup(File);

pub(crate) fn mount_cgroup() -> io::Result<()> {
    mount::mkdir(ROOT, 0o700)?;
    mount::mount(
        Some(c"none"),
        c"/gflux-cgroup",
        Some(c"cgroup2"),
        libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
        None,
    )
}

pub(crate) fn join_workload(directory: &Path) -> io::Result<File> {
    let policy = File::open(directory)?;
    fs::write(directory.join("workload/cgroup.procs"), b"0")?;
    Ok(policy)
}

impl DeviceGroup {
    pub fn join(
        member: Option<&str>,
        limits: Option<&gflux_abi::boot::CgroupResources>,
    ) -> io::Result<Self> {
        if let Some(id) = member {
            return crate::member::join_group(id).map(Self);
        }
        mount_cgroup()?;
        if let Some(resources) = limits {
            crate::cgroup::enable(Path::new(ROOT), resources, false)?;
        }
        fs::create_dir(POLICY)?;
        if let Some(resources) = limits {
            crate::cgroup::configure(Path::new(POLICY), resources)?;
        } else {
            fs::create_dir(Path::new(POLICY).join("workload"))?;
        }
        Ok(Self(join_workload(Path::new(POLICY))?))
    }

    /// Attach before exec, after the trusted init has prepared the device nodes.
    pub fn enforce(&self, rules: &[DeviceRule]) -> io::Result<()> {
        let insns = super::filter::compile(rules);
        let attr = Load {
            program_type: CGROUP_DEVICE_PROGRAM,
            count: insns.len() as u32,
            instructions: insns.as_ptr() as u64,
            license: c"GPL".as_ptr() as u64,
        };
        // SAFETY: attr is the aligned Linux bpf_attr load prefix. Both buffers
        // remain live for the synchronous verifier call.
        let program: OwnedFd = fd(
            unsafe { libc::syscall(libc::SYS_bpf, PROG_LOAD, &attr, size_of::<Load>()) as i32 },
            "load device policy",
        )?;
        let attach = Attach {
            target: self.0.as_raw_fd() as u32,
            program: program.as_raw_fd() as u32,
            attach_type: CGROUP_DEVICE_ATTACH,
            flags: 0,
        };
        // SAFETY: the cgroup and program descriptors are owned across attachment.
        check(
            unsafe { libc::syscall(libc::SYS_bpf, PROG_ATTACH, &attach, size_of::<Attach>()) },
            "attach device policy",
        )?;
        Ok(())
    }
}

#[repr(C)]
struct Load {
    program_type: u32,
    count: u32,
    instructions: u64,
    license: u64,
}

#[repr(C)]
struct Attach {
    target: u32,
    program: u32,
    attach_type: u32,
    flags: u32,
}
