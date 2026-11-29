//! Worker IRQ endpoints owned by one guest instance. Each logical CPU binds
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
        slot.set(module.bind_worker_irq()?)
            .map_err(|_| io::Error::other("IRQ endpoint already bound"))
    }

    pub fn address(&self) -> *mut i32 {
        self.descriptors
            .get_or_init(|| {
                // The bound-worker barrier precedes guest boot. The endpoint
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

    pub fn validate_ipi(&self, cpu: i32, vector: i32) -> i32 {
        if cpu < 0 || cpu as usize >= self.cpus() || vector < 0 {
            -libc::EINVAL
        } else {
            0
        }
    }
}
