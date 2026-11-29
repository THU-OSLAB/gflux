//! Interrupt routes owned by one guest instance. Hardware images receive UITT
//! rows. Signal images receive a table of worker endpoint descriptors.
use crate::device::Module;
use gflux_abi::native;
use std::ffi::c_void;
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};
use std::sync::OnceLock;

struct Uitt {
    #[cfg(target_arch = "x86_64")]
    rows: Box<[native::X86Uipi]>,
    #[cfg(target_arch = "x86_64")]
    _tables: Vec<Box<[i32]>>,
}
// SAFETY: backing tables remain immutable until all workers have retired.
unsafe impl Sync for Uitt {}

enum Transport {
    Hardware(Uitt),
    Signals {
        endpoints: Box<[OnceLock<OwnedFd>]>,
        descriptors: OnceLock<Box<[i32]>>,
    },
}

pub struct Routes(Transport);

impl Routes {
    pub fn signals(cpus: usize) -> Self {
        Self(Transport::Signals {
            endpoints: (0..cpus).map(|_| OnceLock::new()).collect(),
            descriptors: OnceLock::new(),
        })
    }

    pub fn new(module: &Module, cpus: &[usize]) -> io::Result<Self> {
        let mut rows: Vec<_> = (0..cpus.len())
            .map(|_| native::X86Uipi::default())
            .collect();
        let mut tables = Vec::new();
        for row in &mut rows {
            for vector in 0..native::VECTORS {
                let mut table: Box<[i32]> = cpus
                    .iter()
                    .map(|cpu| (vector * module.possible_cpus() + cpu) as i32)
                    .collect();
                row.tables[vector] = table.as_mut_ptr();
                tables.push(table);
            }
        }
        Ok(Self(Transport::Hardware(Uitt {
            rows: rows.into_boxed_slice(),
            _tables: tables,
        })))
    }

    pub fn bind(&self, module: &Module, logical: usize) -> io::Result<()> {
        if let Transport::Signals { endpoints, .. } = &self.0 {
            let slot = endpoints
                .get(logical)
                .ok_or_else(|| io::Error::other("invalid IRQ endpoint"))?;
            slot.set(module.bind_worker_irq()?)
                .map_err(|_| io::Error::other("IRQ endpoint already bound"))?;
        }
        Ok(())
    }

    pub fn address(&self) -> *mut c_void {
        match &self.0 {
            Transport::Hardware(table) => table.rows.as_ptr().cast_mut().cast(),
            Transport::Signals {
                endpoints,
                descriptors,
            } => descriptors
                .get_or_init(|| {
                    // The bound-worker barrier precedes guest boot. The endpoint
                    // owners remain live until all guest CPUs have retired.
                    endpoints
                        .iter()
                        .map(|slot| slot.get().expect("unbound IRQ endpoint").as_raw_fd())
                        .collect()
                })
                .as_ptr()
                .cast_mut()
                .cast(),
        }
    }
    pub fn cpus(&self) -> usize {
        match &self.0 {
            Transport::Hardware(table) => table.rows.len(),
            Transport::Signals { endpoints, .. } => endpoints.len(),
        }
    }
    pub fn validate_ipi(&self, cpu: i32, vector: i32) -> i32 {
        if cpu < 0
            || cpu as usize >= self.cpus()
            || vector < 0
            || native::VECTOR_IPI + vector as usize >= native::VECTORS
        {
            -libc::EINVAL
        } else {
            0
        }
    }
}
