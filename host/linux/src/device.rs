//! The control device and its shared control page are RAII objects owned by
//! one guest instance.
#[cfg(not(feature = "detach"))]
use crate::memory::Mapping;
use gflux_abi::linux::abi as wire;
use std::fs::{File, OpenOptions};
use std::io;
#[cfg(not(feature = "detach"))]
use std::os::fd::AsFd;
#[cfg(feature = "detach")]
use std::os::fd::AsRawFd;
use std::os::unix::fs::OpenOptionsExt;

pub struct Module {
    #[cfg(not(feature = "detach"))]
    _shared: Mapping,
    possible_cpus: usize,
}
impl Module {
    pub fn open(cpus: usize) -> io::Result<Self> {
        #[cfg(feature = "detach")]
        let possible = {
            let control = open(gflux_abi::linux::detach::DEVICE_PATH)?;
            // SAFETY: the CPU count request has no pointer argument.
            let n = unsafe { libc::ioctl(control.as_raw_fd(), wire::POSSIBLE_CPUS, 0) };
            if n < 0 {
                return Err(io::Error::last_os_error());
            }
            n
        };
        #[cfg(not(feature = "detach"))]
        let (shared, counts, possible) = {
            let control = open(wire::DEVICE_PATH)?;
            let shared = Mapping::device(control.as_fd(), 2 << 20)?;
            let counts = shared.address() as *mut wire::SharedCpuCounts;
            // SAFETY: the control page is mapped for the lifetime of shared.
            let possible = unsafe { (&raw const (*counts).nr_cpus).read_volatile() };
            (shared, counts, possible)
        };
        if possible <= 0 || possible > 16384 || cpus == 0 || cpus > possible as usize {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "invalid module CPU geometry",
            ));
        }
        #[cfg(not(feature = "detach"))]
        unsafe {
            (&raw mut (*counts).used_cpus).write_volatile(cpus as i32);
        }
        Ok(Self {
            #[cfg(not(feature = "detach"))]
            _shared: shared,
            possible_cpus: possible as usize,
        })
    }
    pub fn possible_cpus(&self) -> usize {
        self.possible_cpus
    }
}

fn open(path: &str) -> io::Result<File> {
    OpenOptions::new()
        .read(true)
        .write(true)
        .custom_flags(libc::O_CLOEXEC)
        .open(path)
}
