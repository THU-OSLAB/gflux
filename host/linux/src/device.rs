//! The control device and its shared control page are RAII objects owned by
//! one guest instance.
use crate::memory::Mapping;
use gflux_abi::linux::abi as wire;
use std::fs::{File, OpenOptions};
use std::io;
use std::os::fd::{AsFd, AsRawFd};
use std::os::unix::fs::OpenOptionsExt;

pub struct Module {
    control: File,
    _shared: Mapping,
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
            _shared: shared,
            possible_cpus: possible as usize,
        })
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
