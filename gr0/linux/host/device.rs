//! Linux capabilities are owned by RAII objects; per-CPU registrations borrow
//! their signal stack, so a live kernel entry cannot outlive its saved frames.
use crate::{kernel::Kernel, memory::Mapping, signal::SignalStack};
use gflux_abi::{linux as wire, native};
use std::fs::{File, OpenOptions};
use std::io;
use std::os::fd::{AsFd, AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;

pub struct Module {
    control: File,
    shared: Option<Mapping>,
    possible_cpus: usize,
}
impl Module {
    pub fn open(cpus: usize) -> io::Result<Self> {
        let control = open("/dev/flux")?;
        let shared = Mapping::device(control.as_fd(), 2 << 20)?;
        let possible = unsafe { (shared.address() as *const i32).read_volatile() };
        if possible <= 0 || possible > 16384 || cpus == 0 || cpus > possible as usize {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "invalid module CPU geometry",
            ));
        }
        unsafe {
            ((shared.address() + 4) as *mut i32).write_volatile(cpus as i32);
        }
        Ok(Self {
            control,
            shared: Some(shared),
            possible_cpus: possible as usize,
        })
    }
    /// Open the instance control device without mapping the hardware UINTR page.
    pub fn open_for_signals(cpus: usize) -> io::Result<Self> {
        let control = open("/dev/flux")?;
        let possible = unsafe { libc::ioctl(control.as_raw_fd(), wire::POSSIBLE_CPUS as _, 0) };
        if possible < 0 {
            return Err(io::Error::last_os_error());
        }
        if cpus == 0 || cpus > possible as usize {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "invalid worker count",
            ));
        }
        Ok(Self {
            control,
            shared: None,
            possible_cpus: possible as usize,
        })
    }

    /// Bind the calling worker and return its close-on-exec software IRQ endpoint.
    pub fn bind_worker_irq(&self) -> io::Result<OwnedFd> {
        let fd = unsafe { libc::ioctl(self.control.as_raw_fd(), wire::BIND_WORKER_IRQ as _, 0) };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: BIND_WORKER_IRQ transfers a new fd to the caller.
        Ok(unsafe { OwnedFd::from_raw_fd(fd) })
    }

    pub fn possible_cpus(&self) -> usize {
        self.possible_cpus
    }
    pub fn finish_shared_setup(&self) -> io::Result<()> {
        command(&self.control, wire::END_SHARED, 0)
    }
    /// Hardware control-page address. Signal-only instances have no such mapping.
    pub fn shared_address(&self) -> usize {
        self.shared.as_ref().map_or(0, Mapping::address)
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

pub struct Registration<'a> {
    interrupt: File,
    registered: bool,
    _stack: &'a SignalStack,
}

impl<'a> Registration<'a> {
    pub fn bind(kernel: &Kernel, cpu: usize, stack: &'a SignalStack) -> io::Result<Self> {
        let mut owner = Self {
            interrupt: open("/dev/flux_uintr")?,
            registered: false,
            _stack: stack,
        };
        #[cfg(target_arch = "x86_64")]
        {
            let setup = native::UintrSetup {
                handler: kernel.interrupt_entry as usize as u64,
                host_tls: crate::host::arch::x86::tls() as u64,
                signal_stack: stack.address() as u64,
                signal_slot_bytes: stack.slot_bytes() as u64,
                logical_cpu: cpu.try_into().map_err(io::Error::other)?,
                reserved: 0,
                synthetic_handler: kernel.synthetic_entry as usize as u64,
            };
            command(
                &owner.interrupt,
                wire::UINTR_SETUP,
                &setup as *const _ as usize,
            )?;
            owner.registered = true;
        }
        Ok(owner)
    }
}

impl Drop for Registration<'_> {
    fn drop(&mut self) {
        if !self.registered {
            return;
        }
        unsafe {
            crate::host::arch::x86::disable_notifications();
        }
        self.registered = false;
    }
}
