//! cgroup placement of the workload and attachment of its compiled device filter.
use crate::cgroup;
use crate::syscall::{check, fd};
use gflux_abi::launch::DeviceRule;
use std::fs::{self, File};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};
use std::path::Path;

const PROG_LOAD: u32 = 5;
const PROG_ATTACH: u32 = 8;
const CGROUP_DEVICE_PROGRAM: u32 = 15;
const CGROUP_DEVICE_ATTACH: u32 = 6;

/// Holds the policy cgroup open across the child's cgroup namespace transition.
pub struct DeviceGroup(File);

impl DeviceGroup {
    /// Place the calling workload process in its policy cgroup leaf and return
    /// a handle to the ancestor directory where device rules are attached.
    pub fn join(
        member: Option<&str>,
        limits: Option<&gflux_abi::boot::CgroupResources>,
    ) -> io::Result<Self> {
        if let Some(id) = member {
            return crate::member::join_group(id).map(Self);
        }
        cgroup::mount()?;
        let root = Path::new(cgroup::MOUNT);
        if let Some(resources) = limits {
            cgroup::enable(root, resources, false)?;
        }
        let policy = root.join("policy");
        fs::create_dir(&policy)?;
        if let Some(resources) = limits {
            cgroup::configure(&policy, resources)?;
        } else {
            fs::create_dir(policy.join("workload"))?;
        }
        Ok(Self(cgroup::join_workload(&policy)?))
    }

    /// Attach the compiled eBPF device filter before exec, after the trusted
    /// init has prepared the device nodes.
    pub fn enforce(&self, rules: &[DeviceRule]) -> io::Result<()> {
        let insns = super::filter::compile(rules);
        let attr = Load {
            program_type: CGROUP_DEVICE_PROGRAM,
            count: insns.len() as u32,
            instructions: insns.as_ptr() as u64,
            license: c"GPL".as_ptr() as u64,
        };
        // SAFETY: attr is the aligned Linux bpf_attr load prefix whose buffers
        // remain live for the synchronous verifier call; on success BPF_PROG_LOAD
        // returns a freshly acquired owned BPF program descriptor.
        let program: OwnedFd = unsafe {
            fd(
                libc::syscall(libc::SYS_bpf, PROG_LOAD, &attr, size_of::<Load>()) as i32,
                "load device policy",
            )
        }?;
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
