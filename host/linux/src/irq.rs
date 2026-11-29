//! Host thread IRQ endpoints owned by one guest instance. Each logical CPU binds
//! its own endpoint descriptor before the guest can post a notification.
use crate::device::Module;
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};
use std::sync::OnceLock;

pub struct Routes {
    endpoints: Box<[OnceLock<OwnedFd>]>,
    descriptors: OnceLock<Box<[i32]>>,
}

impl Routes {
    pub fn new(cpus: usize) -> Self {
        Self {
            endpoints: (0..cpus).map(|_| OnceLock::new()).collect(),
            descriptors: OnceLock::new(),
        }
    }

    pub fn bind(&self, module: &Module, logical: usize) -> io::Result<()> {
        let slot = self
            .endpoints
            .get(logical)
            .ok_or_else(|| io::Error::other("invalid IRQ endpoint"))?;
        slot.set(module.bind_host_thread_irq()?)
            .map_err(|_| io::Error::other("IRQ endpoint already bound"))
    }

    pub fn address(&self) -> *mut i32 {
        self.descriptors
            .get_or_init(|| {
                // The host thread binding barrier precedes guest boot. The endpoint
                // owners remain live until all guest CPUs have retired.
                self.endpoints
                    .iter()
                    .map(|slot| slot.get().expect("unbound IRQ endpoint").as_raw_fd())
                    .collect()
            })
            .as_ptr()
            .cast_mut()
    }

    pub fn cpus(&self) -> usize {
        self.endpoints.len()
    }
}
