//! Linux capabilities are owned by RAII objects; per-CPU registrations borrow
//! their signal stack, so a live kernel entry cannot outlive its saved frames.
#[cfg(target_arch = "riscv64")]
use crate::memory::PAGE_SIZE;
use crate::{kernel::Kernel, memory::Mapping, protection::Protection, signal::SignalStack};
use gflux_abi::{linux as wire, native};
use std::fs::{File, OpenOptions};
use std::io;
#[cfg(target_arch = "x86_64")]
use std::os::fd::OwnedFd;
use std::os::fd::{AsFd, AsRawFd};
use std::os::unix::fs::OpenOptionsExt;

pub struct Module {
    control: File,
    shared: Mapping,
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
            shared,
            possible_cpus: possible as usize,
        })
    }
    pub fn possible_cpus(&self) -> usize {
        self.possible_cpus
    }
    pub fn finish_shared_setup(&self) -> io::Result<()> {
        command(&self.control, wire::END_SHARED, 0)
    }
    pub fn shared_address(&self) -> usize {
        self.shared.address()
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
    #[cfg(target_arch = "riscv64")]
    protection: Option<File>,
    #[cfg(target_arch = "riscv64")]
    gate: Option<Mapping>,
    #[cfg(target_arch = "riscv64")]
    doorbell: Option<Mapping>,
    registered: bool,
    #[cfg(target_arch = "riscv64")]
    receiver: u64,
    _stack: &'a SignalStack,
}

impl<'a> Registration<'a> {
    pub fn bind(
        kernel: &Kernel,
        protection: &Protection,
        cpu: usize,
        stack: &'a SignalStack,
    ) -> io::Result<Self> {
        protection.protect_thread()?;
        let mut owner = Self {
            interrupt: open(if cfg!(target_arch = "riscv64") {
                "/dev/uintr"
            } else {
                "/dev/flux_uintr"
            })?,
            #[cfg(target_arch = "riscv64")]
            protection: None,
            #[cfg(target_arch = "riscv64")]
            gate: None,
            #[cfg(target_arch = "riscv64")]
            doorbell: None,
            registered: false,
            #[cfg(target_arch = "riscv64")]
            receiver: 0,
            _stack: stack,
        };
        #[cfg(target_arch = "x86_64")]
        {
            let setup = native::UintrSetup {
                handler: kernel.interrupt_entry as usize as u64,
                host_tls: crate::arch::tls() as u64,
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
        #[cfg(target_arch = "riscv64")]
        {
            let mut caps = wire::InterruptCaps::default();
            command(
                &owner.interrupt,
                wire::GET_CAPS,
                &mut caps as *mut _ as usize,
            )?;
            if caps.abi_version != wire::INTERRUPT_ABI
                || caps.state_mode != wire::INTERRUPT_CSR_STATE
                || caps.features & wire::CAP_DOORBELL == 0
            {
                return Err(io::Error::new(
                    io::ErrorKind::Unsupported,
                    "native UINTR ABI 2 with trusted doorbells is required",
                ));
            }
            owner.gate = Some(Mapping::stack(65536)?);
            let gate = owner.gate.as_ref().unwrap();
            let binding = gate.address() as *mut native::RiscvBinding;
            unsafe {
                binding.write(native::RiscvBinding {
                    gate: native::RiscvGate {
                        host_tp: crate::arch::tls() as u64,
                        host_gp: crate::arch::gp() as u64,
                        stack: (gate.address() + gate.len()) as u64,
                        cpu: cpu as u64,
                        ..native::RiscvGate::default()
                    },
                    interrupt_fd: owner.interrupt.as_raw_fd() as i64,
                    protection_fd: -1,
                });
                protection.kernel(
                    gate.address(),
                    gate.len(),
                    libc::PROT_READ | libc::PROT_WRITE,
                )?;
            }
            let handler = wire::InterruptHandler {
                address: kernel.interrupt_entry as usize as u64,
                ..Default::default()
            };
            command(
                &owner.interrupt,
                wire::REGISTER_HANDLER,
                &handler as *const _ as usize,
            )?;
            owner.registered = true;
            let mask = (1u64 << 63) | ((1 << native::VECTORS) - 1);
            unsafe {
                core::arch::asm!("csrw 0x040, {gate}", "csrw 0x004, {mask}", gate=in(reg) binding, mask=in(reg) mask);
            }
            let mut route = wire::Doorbell::default();
            command(
                &owner.interrupt,
                wire::REGISTER_DOORBELL,
                &mut route as *mut _ as usize,
            )?;
            if route.tid == 0
                || route.flags != 1
                || route.map_bytes != PAGE_SIZE as u64
                || route.reserved != 0
            {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "invalid native doorbell binding",
                ));
            }
            owner.doorbell = Some(Mapping::device(owner.interrupt.as_fd(), PAGE_SIZE)?);
            let page = owner.doorbell.as_ref().unwrap();
            unsafe {
                protection.kernel(
                    page.address(),
                    page.len(),
                    libc::PROT_READ | libc::PROT_WRITE,
                )?;
            }
            if kernel.description().features & native::MPK != 0 {
                let fd = open("/dev/mpk")?;
                let (start, length) = stack.arena();
                unsafe {
                    protection.kernel(start, length, libc::PROT_READ | libc::PROT_WRITE)?;
                }
                let setup = wire::ProtectionSetup {
                    entry: kernel.interrupt_entry as usize as u64,
                    scratch: binding as usize as u64,
                    signal_entry: crate::signal::entry_address(true) as u64,
                    application_rights: kernel.description().application_rights as u64,
                };
                command(&fd, wire::ENABLE_PROTECTION, &setup as *const _ as usize)?;
                unsafe {
                    (*binding).protection_fd = fd.as_raw_fd() as i64;
                }
                owner.protection = Some(fd);
            } else {
                if caps.features & wire::CAP_SIGNAL_CONTEXT == 0 {
                    return Err(io::Error::new(
                        io::ErrorKind::Unsupported,
                        "native signal context is required",
                    ));
                }
                let context = wire::SignalContext {
                    scratch: binding as usize as u64,
                    reserved: 0,
                };
                command(
                    &owner.interrupt,
                    wire::REGISTER_SIGNAL_CONTEXT,
                    &context as *const _ as usize,
                )?;
            }
            owner.receiver = route.tid as u64;
        }
        Ok(owner)
    }

    #[cfg(target_arch = "riscv64")]
    pub fn route(&self) -> native::RiscvUipi {
        native::RiscvUipi {
            page: self.doorbell.as_ref().unwrap().address() as *mut u64,
            receiver: self.receiver,
        }
    }

    #[cfg(target_arch = "x86_64")]
    pub fn sender() -> io::Result<OwnedFd> {
        let fd = open("/dev/flux_uintr")?;
        command(&fd, wire::UINTR_SETUP, 0)?;
        Ok(fd.into())
    }
}

impl Drop for Registration<'_> {
    fn drop(&mut self) {
        if !self.registered {
            return;
        }
        unsafe {
            crate::arch::disable_notifications();
        }
        #[cfg(target_arch = "riscv64")]
        {
            // Stop the timer CSR before withdrawing its receiver.
            unsafe {
                core::arch::asm!("csrw 0x800, {}", in(reg) usize::MAX);
            }
            if let Some(fd) = &self.protection
                && command(fd, wire::DISABLE_PROTECTION, 0).is_err()
            {
                unsafe {
                    libc::_exit(1);
                }
            }
            if command(&self.interrupt, wire::UNREGISTER_HANDLER, 0).is_err() {
                unsafe {
                    libc::_exit(1);
                }
            }
        }
        self.registered = false;
    }
}
