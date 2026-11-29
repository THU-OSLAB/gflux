//! The control device, its shared control page and the per-host-thread IRQ
//! endpoints are RAII objects owned by one guest instance.
use crate::memory::Mapping;
use gflux_abi::linux::abi as wire;
use std::fs::{File, OpenOptions};
use std::io;
use std::os::fd::{AsFd, AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;

pub struct Module {
    control: File,
    shared: Mapping,
    possible_cpus: usize,
}
impl Module {
    pub fn open(cpus: usize) -> io::Result<Self> {
        let control = open(wire::DEVICE_PATH)?;
        let shared = Mapping::device(control.as_fd(), 2 << 20)?;
        let counts = shared.address() as *mut wire::SharedCpuCounts;
        let possible = unsafe { (&raw const (*counts).nr_cpus).read_volatile() };
        if possible <= 0 || possible > 16384 || cpus == 0 || cpus > possible as usize {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "invalid module CPU geometry",
            ));
        }
        unsafe {
            (&raw mut (*counts).used_cpus).write_volatile(cpus as i32);
        }
        Ok(Self {
            control,
            shared,
            possible_cpus: possible as usize,
        })
    }
    /// Bind the calling host thread and return its close-on-exec software IRQ endpoint.
    pub fn bind_host_thread_irq(&self) -> io::Result<OwnedFd> {
        let fd = unsafe { libc::ioctl(self.control.as_raw_fd(), wire::BIND_THREAD_IRQ as _, 0) };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: BIND_THREAD_IRQ transfers a new fd to the caller.
        Ok(unsafe { OwnedFd::from_raw_fd(fd) })
    }

    pub fn possible_cpus(&self) -> usize {
        self.possible_cpus
    }
    pub fn finish_shared_setup(&self) -> io::Result<()> {
        command(&self.control, wire::END_SHARED, 0)
    }
}

pub fn open(path: &str) -> io::Result<File> {
    OpenOptions::new()
        .read(true)
        .write(true)
        .custom_flags(libc::O_CLOEXEC)
        .open(path)
}

pub fn command(fd: &impl AsRawFd, request: u64, value: usize) -> io::Result<()> {
    if unsafe { libc::ioctl(fd.as_raw_fd(), request as libc::c_ulong, value) } < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}
